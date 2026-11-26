/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 sxzc (xzc@example.com)
 */

/* sim_engine.c —— 飞行仿真引擎实现
 *
 * 单引擎线程遍历所有活跃会话(SimSession)，按 user_id 索引：
 *   - 100ms 周期：推进 playing 会话的 virtual_time
 *   - 500ms 周期：检测 plan-vs-plan 间隔冲突 + 空域入侵，写/恢复仿真告警
 *   - 60s  周期：GC 超时会话(30min 无活动)
 *
 * 持锁原则：引擎线程对每会话短暂加锁(仅推进 vt+快照位置+更新 active_alerts)，
 * DB 调用(db_alert_create/resolve/db_airspace_check_violation)在锁外执行。
 *
 * 与真实航迹(track_generator/alerts)严格隔离：仿真告警只写 alerts 表
 * (flight_plan_id 非 NULL)，绝不调 track_start/alerts_update_position/alert_check_track。
 */

#define _GNU_SOURCE
#include "sim_engine.h"
#include "database.h"
#include "geo_shared.h"
#include "sim_websocket.h"    /* 仿真状态 WS 推送 */

#include <cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <sys/time.h>

/* 航迹颜色调色板(与前端 Simulation.vue TRACK_COLORS 一致) */
static const char *SIM_TRACK_COLORS[] = {
    "#67c23a", "#409eff", "#e6a23c", "#f56c6c",
    "#9c27b0", "#00bcd4", "#ff9800", "#3f51b5",
    "#795548", "#607d8b", "#cddc39", "#ff5722"
};
#define SIM_COLOR_N (int)(sizeof(SIM_TRACK_COLORS)/sizeof(SIM_TRACK_COLORS[0]))

/* 告警类型名(对应 alerts 表 alert_type 字段) */
static const char *SIM_ALERT_TYPE_NAME[SIM_AT_COUNT] = {
    "sep_horizontal", "airspace_prohibited", "airspace_restricted"
};
static const char *SIM_ALERT_SEVERITY[SIM_AT_COUNT] = {
    "critical", "critical", "warning"
};

/* 告警宽限期(虚拟时间秒): 高倍速下500ms检测周期对应大量虚拟时间，
 * 冲突可能在两个检测点间短暂消失。宽限期内不解除告警，避免闪烁。 */
#define SIM_ALERT_GRACE_VT_SEC  120.0

/* ---------- 全局会话表 ---------- */
static SimSession g_sessions[SIM_MAX_SESSIONS];
static pthread_mutex_t g_sessions_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_t       g_engine_tid = 0;
static int             g_engine_running = 0;

/* ---------- 工具：wall clock 秒(双精度) ---------- */
static double now_sec(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec + (double)tv.tv_usec / 1000000.0;
}

/* "YYYY-MM-DD HH:MM:SS" → epoch 秒(本地时区)，失败返回 -1 */
static time_t parse_datetime(const char *s)
{
    if (!s || !s[0]) return -1;
    struct tm tmv = {0};
    char *ret = strptime(s, "%Y-%m-%d %H:%M:%S", &tmv);
    if (!ret || *ret != '\0') return -1;
    return mktime(&tmv);
}

/* ---------- 会话查找/创建 ---------- */

/* 查找或创建 user_id 对应的会话，返回索引，-1=表满。
 * 调用方持有 g_sessions_mtx。 */
static int session_find_or_create(int user_id)
{
    int free_slot = -1;
    for (int i = 0; i < SIM_MAX_SESSIONS; i++) {
        if (g_sessions[i].in_use && g_sessions[i].user_id == user_id) return i;
        if (!g_sessions[i].in_use && free_slot < 0) free_slot = i;
    }
    if (free_slot < 0) return -1;
    SimSession *s = &g_sessions[free_slot];
    memset(s, 0, sizeof(*s));
    s->in_use = 1;
    s->user_id = user_id;
    pthread_mutex_init(&s->mtx, NULL);
    s->speed = 4;
    s->last_active = time(NULL);
    return free_slot;
}

/* 查找已存在的会话，返回索引，-1=不存在(调用方持有 g_sessions_mtx) */
static int session_find(int user_id)
{
    for (int i = 0; i < SIM_MAX_SESSIONS; i++)
        if (g_sessions[i].in_use && g_sessions[i].user_id == user_id) return i;
    return -1;
}

/* ---------- 位置计算(移植自 Simulation.vue:473-506) ---------- */

/* 给定上下文与虚拟时刻(当天秒)，返回 1=有位置(out 填充)，0=超出范围。
 * 投影模式支持 VTOL 四阶段(起飞→巡航→悬停→降落)和固定翼梯形高度剖面。 */
static int sim_compute_position(const SimPlanCtx *ctx, double vtime, SimPoint *out)
{
    if (!ctx || !out) return 0;
    if (ctx->bar_duration_sec <= 0) return 0;
    double dt = vtime - ctx->bar_start_sec;
    if (dt < 0 || dt > ctx->bar_duration_sec) return 0;

    /* 终止：飞机不再显示 */
    if (ctx->disp_terminated) return 0;

    /* HEADING dispatch: 优先级最高，replay/projection 模式均生效。
     * 从调度时刻的当前位置起按指定航向直线飞行，偏离航线/历史航迹。
     * 必须在 replay 检查之前，否则有历史数据的计划会跳过航向调度。 */
    if (ctx->disp_heading_vt > 0 && vtime >= ctx->disp_heading_vt) {
        double h_spd = ctx->flight_speed > 0 ? (double)ctx->flight_speed : 200.0;
        if (ctx->disp_speed_kmh > 0) h_spd = ctx->disp_speed_kmh;
        double h_alt = ctx->flight_altitude > 0 ? (double)ctx->flight_altitude : 3000.0;
        if (ctx->disp_alt_m > 0) h_alt = ctx->disp_alt_m;
        double heading_elapsed = vtime - ctx->disp_heading_vt;
        double dist_flown = heading_elapsed * h_spd;
        double dest_lat, dest_lon;
        destination_point(ctx->disp_heading_from_lat, ctx->disp_heading_from_lon,
                          ctx->disp_heading_val, dist_flown, &dest_lat, &dest_lon);
        out->lat = dest_lat;
        out->lon = dest_lon;
        out->alt = h_alt;
        out->vel = h_spd;
        out->heading = ctx->disp_heading_val;
        out->ts = vtime;
        return 1;
    }

    if (ctx->mode == 1 && ctx->history_len > 1) {
        /* replay：浮点索引在历史点间大圆插值，alt/vel/heading 线性插值。
         * 历史点已含 VTOL/悬停(由 track_generator 生成)，无需分阶段处理。
         * HEADING dispatch 已在上方提前处理(优先于 replay)。 */
        double p = dt / ctx->bar_duration_sec;
        int N = ctx->history_len;
        double fIdx = p * (N - 1);
        int i = (int)floor(fIdx);
        if (i < 0) i = 0;
        if (i >= N - 1) i = N - 2;
        double f = fIdx - i;
        const SimPoint *a = &ctx->history[i];
        const SimPoint *b = &ctx->history[i + 1];
        double olat, olon;
        gc_interpolate(a->lat, a->lon, b->lat, b->lon, f, &olat, &olon);
        out->lat = olat;
        out->lon = olon;
        out->alt = a->alt + (b->alt - a->alt) * f;
        out->vel = a->vel + (b->vel - a->vel) * f;
        out->heading = a->heading + (b->heading - a->heading) * f;
        out->ts = vtime;
        return 1;
    }

    /* === projection 模式：分阶段计算位置 + 实时调度 === */
    double flight_alt = ctx->flight_altitude > 0 ? (double)ctx->flight_altitude : 3000.0;
    double spd_ms     = ctx->flight_speed > 0 ? (double)ctx->flight_speed : 200.0;

    /* 调度：速度/高度覆盖 */
    if (ctx->disp_speed_kmh > 0)  spd_ms = ctx->disp_speed_kmh;  /* 内部存储已为 m/s */
    if (ctx->disp_alt_m > 0)      flight_alt = ctx->disp_alt_m;

    /* 阶段1：VTOL 垂直起飞(在 wps[0] 原地爬升) */
    if (ctx->vtol_capable && ctx->vtol_takeoff_sec > 0 && dt < ctx->vtol_takeoff_sec) {
        out->lat = ctx->wps[0].lat;
        out->lon = ctx->wps[0].lon;
        out->alt = flight_alt * (dt / ctx->vtol_takeoff_sec);
        out->vel = 0;
        out->heading = 0;
        out->ts = vtime;
        return 1;
    }

    /* 阶段4：VTOL 垂直降落(在 wps[n-1] 原地下降) */
    if (ctx->vtol_capable && ctx->vtol_landing_sec > 0 &&
        dt > ctx->bar_duration_sec - ctx->vtol_landing_sec) {
        double landing_elapsed = dt - (ctx->bar_duration_sec - ctx->vtol_landing_sec);
        out->lat = ctx->wps[ctx->n_wp - 1].lat;
        out->lon = ctx->wps[ctx->n_wp - 1].lon;
        out->alt = flight_alt * (1.0 - landing_elapsed / ctx->vtol_landing_sec);
        out->vel = 0;
        out->heading = 0;
        out->ts = vtime;
        return 1;
    }

    /* 阶段2+3：巡航段(逐段插值) + 悬停 + 调度等待 + 直飞 */
    double cruise_elapsed = dt - ctx->vtol_takeoff_sec;

    /* --- 调度：HOLD 等待 --- */
    if (ctx->disp_hold_sec > 0 && ctx->disp_hold_vt > 0) {
        double hold_start_dt = ctx->disp_hold_vt - ctx->bar_start_sec - ctx->vtol_takeoff_sec;
        double hold_end_dt   = hold_start_dt + ctx->disp_hold_sec;
        if (cruise_elapsed >= hold_start_dt && cruise_elapsed < hold_end_dt) {
            /* 在等待点停留 */
            out->lat = ctx->disp_hold_lat;
            out->lon = ctx->disp_hold_lon;
            out->alt = flight_alt;
            out->vel = 0;
            out->heading = 0;
            out->ts = vtime;
            return 1;
        }
        if (cruise_elapsed >= hold_end_dt) {
            /* 等待已结束：扣除等待时间 */
            cruise_elapsed -= ctx->disp_hold_sec;
        }
    }

    /* --- 调度：DIRECT_TO_WP 直飞 --- */
    if (ctx->disp_direct_wp >= 0 && ctx->disp_direct_vt > 0 && ctx->disp_direct_wp < ctx->n_wp) {
        double direct_start_dt = ctx->disp_direct_vt - ctx->bar_start_sec - ctx->vtol_takeoff_sec;
        if (cruise_elapsed >= direct_start_dt) {
            double direct_elapsed = cruise_elapsed - direct_start_dt;
            double direct_flown   = direct_elapsed * spd_ms;
            double tgt_lat = ctx->wps[ctx->disp_direct_wp].lat;
            double tgt_lon = ctx->wps[ctx->disp_direct_wp].lon;
            if (direct_flown < ctx->disp_direct_total) {
                /* 直飞中：在起点和目标航点间大圆插值 */
                double f = ctx->disp_direct_total > 0 ? direct_flown / ctx->disp_direct_total : 1.0;
                if (f > 1.0) f = 1.0;
                double olat, olon;
                gc_interpolate(ctx->disp_direct_from_lat, ctx->disp_direct_from_lon,
                               tgt_lat, tgt_lon, f, &olat, &olon);
                out->lat = olat;
                out->lon = olon;
                out->alt = flight_alt;
                out->vel = spd_ms;
                out->heading = bearing(ctx->disp_direct_from_lat, ctx->disp_direct_from_lon,
                                       tgt_lat, tgt_lon);
                out->ts = vtime;
                return 1;
            } else {
                /* 直飞完成：接续到目标航点的累计距离，继续沿航线飞行 */
                double direct_time = ctx->disp_direct_total / spd_ms;
                double after_elapsed = direct_elapsed - direct_time;
                double dist = ctx->disp_direct_route_d + after_elapsed * spd_ms;
                RouteProj rp;
                if (!project_along_route(ctx->wps, ctx->n_wp, dist, &rp)) return 0;
                out->lat = rp.lat;
                out->lon = rp.lon;
                out->heading = rp.heading;
                out->alt = flight_alt;  /* 按计划高度飞行 */
                out->vel = spd_ms;
                out->ts = vtime;
                return 1;
            }
        }
    }

    /* --- 普通巡航段 + 计划级悬停 --- */
    double dist;

    if (ctx->hover_sec > 0 && ctx->hover_point_idx > 0 &&
        ctx->hover_point_idx < ctx->n_wp) {
        double time_to_hover = ctx->hover_dist / spd_ms;
        if (cruise_elapsed < time_to_hover) {
            /* 悬停前巡航 */
            dist = cruise_elapsed * spd_ms;
        } else if (cruise_elapsed < time_to_hover + ctx->hover_sec) {
            /* 悬停中：停留在 hover_point_idx 航点 */
            int hi = ctx->hover_point_idx;
            out->lat = ctx->wps[hi].lat;
            out->lon = ctx->wps[hi].lon;
            out->alt = flight_alt;
            out->vel = 0;
            out->heading = bearing(ctx->wps[hi-1].lat, ctx->wps[hi-1].lon,
                                   ctx->wps[hi].lat, ctx->wps[hi].lon);
            out->ts = vtime;
            return 1;
        } else {
            /* 悬停后巡航：扣除悬停时间 */
            dist = (cruise_elapsed - ctx->hover_sec) * spd_ms;
        }
    } else {
        dist = cruise_elapsed * spd_ms;
    }

    /* 沿航线行进 dist 米 */
    RouteProj rp;
    if (!project_along_route(ctx->wps, ctx->n_wp, dist, &rp)) return 0;
    out->lat = rp.lat;
    out->lon = rp.lon;
    out->heading = rp.heading;

    /* 按计划高度飞行(恒高)，不使用梯形高度剖面 */
    out->alt = flight_alt;
    out->vel = spd_ms;
    out->ts = vtime;
    return 1;
}

/* ---------- 构建 SimPlanCtx(移植自 Simulation.vue:432-461) ---------- */

/* 解析 db_adsb_list_asc 返回的 JSON 为 SimPoint 数组，返回点数，0=失败/空 */
static int parse_history_json(const char *json, SimPoint **out_arr)
{
    *out_arr = NULL;
    if (!json) return 0;
    cJSON *arr = cJSON_Parse(json);
    if (!arr || !cJSON_IsArray(arr)) { if (arr) cJSON_Delete(arr); return 0; }
    int n = cJSON_GetArraySize(arr);
    if (n == 0) { cJSON_Delete(arr); return 0; }
    SimPoint *pts = calloc(n, sizeof(SimPoint));
    if (!pts) { cJSON_Delete(arr); return 0; }
    int cnt = 0;
    for (int i = 0; i < n; i++) {
        cJSON *it = cJSON_GetArrayItem(arr, i);
        cJSON *jlat = cJSON_GetObjectItem(it, "lat");
        cJSON *jlon = cJSON_GetObjectItem(it, "lon");
        cJSON *jalt = cJSON_GetObjectItem(it, "alt");
        cJSON *jvel = cJSON_GetObjectItem(it, "vel");
        cJSON *jhdg = cJSON_GetObjectItem(it, "heading");
        cJSON *jts  = cJSON_GetObjectItem(it, "ts");
        if (!jlat || !jlon) continue;
        pts[cnt].lat = jlat->valuedouble;
        pts[cnt].lon = jlon->valuedouble;
        pts[cnt].alt = jalt ? jalt->valuedouble : 0;
        pts[cnt].vel = jvel ? jvel->valuedouble : 0;
        pts[cnt].heading = jhdg ? jhdg->valuedouble : 0;
        pts[cnt].ts = (jts && cJSON_IsNumber(jts)) ? jts->valuedouble : 0;
        cnt++;
    }
    cJSON_Delete(arr);
    *out_arr = pts;
    return cnt;
}

/* 取该 epoch 时刻在一天内的秒数(0~86399，本地时区)。
 * 用 localtime 的时分秒而非 epoch-today_midnight：历史航迹常在昨天/前天，
 * 减今天0点会得负数被规范化为0，导致所有 bar 堆在 0 点、看不出开始时刻差异。 */
static double sec_of_day(double epoch_sec)
{
    time_t t = (time_t)epoch_sec;
    struct tm tmv;
    localtime_r(&t, &tmv);
    return (double)(tmv.tm_hour * 3600 + tmv.tm_min * 60 + tmv.tm_sec);
}

/* 构建单个计划的上下文。返回 0=成功，-1=失败。
 * 调用方不持有任何锁(本函数做 DB 查询)。 */
static int sim_build_plan_ctx(int plan_id, const char *start_time_override,
                              int color_idx, SimPlanCtx *ctx)
{
    memset(ctx, 0, sizeof(*ctx));
    ctx->plan_id = plan_id;
    ctx->color_idx = color_idx;
    const char *hex = SIM_TRACK_COLORS[color_idx % SIM_COLOR_N];
    snprintf(ctx->color_hex, sizeof(ctx->color_hex), "%s", hex);
    ctx->hover_point_idx = -1;  /* 默认不悬停 */
    /* 实时调度字段初始化(memset 已置0，显式设置 disp_direct_wp=-1) */
    ctx->disp_direct_wp = -1;
    ctx->disp_terminated = 0;
    ctx->disp_speed_kmh = 0;
    ctx->disp_alt_m = 0;
    ctx->disp_hold_vt = 0;
    ctx->disp_hold_sec = 0;
    ctx->disp_direct_vt = 0;
    ctx->disp_direct_total = 0;
    ctx->disp_direct_route_d = 0;
    ctx->disp_heading_vt = 0;
    ctx->disp_heading_val = 0;
    ctx->disp_heading_from_lat = 0;
    ctx->disp_heading_from_lon = 0;
    ctx->disp_note[0] = '\0';

    /* 一次性 JOIN 取出全部字段(含性能+悬停参数) */
    PlanDetail d = {0};
    if (db_plan_get_sim_detail(plan_id, &d) != 0) return -1;

    ctx->route_id         = d.route_id;
    ctx->aircraft_id      = d.aircraft_id;
    ctx->flight_altitude  = d.flight_altitude;
    ctx->flight_speed     = d.flight_speed;
    snprintf(ctx->direction, sizeof(ctx->direction), "%s", d.direction);
    snprintf(ctx->plan_name, sizeof(ctx->plan_name), "%s", d.plan_name);
    snprintf(ctx->callsign, sizeof(ctx->callsign), "%s", d.callsign);
    snprintf(ctx->icao24, sizeof(ctx->icao24), "%s", d.icao24);
    snprintf(ctx->aircraft_category, sizeof(ctx->aircraft_category), "%s", d.aircraft_category);
    /* 性能参数 */
    ctx->climb_rate       = d.climb_rate;
    ctx->descent_rate     = d.descent_rate;
    ctx->vert_climb_rate  = d.vert_climb_rate;
    ctx->vtol_capable     = d.vtol_capable;
    /* 悬停参数 */
    ctx->hover_point_idx  = d.hover_point_idx;
    ctx->hover_duration   = d.hover_duration;

    /* 解析航点 */
    ctx->n_wp = parse_waypoints(d.waypoints, ctx->wps, SIM_MAX_WAYPOINTS);
    /* reverse 时反转航点(与 track_generator.c 一致)。
     * hover_point_idx 不需翻转：前端提交的是反转后序号(与 direction 处理一致)。 */
    if (strcmp(d.direction, "reverse") == 0 && ctx->n_wp > 1) {
        for (int i = 0, j = ctx->n_wp - 1; i < j; i++, j--) {
            Waypoint tmp = ctx->wps[i];
            ctx->wps[i] = ctx->wps[j];
            ctx->wps[j] = tmp;
        }
    }
    ctx->route_len = route_length(ctx->wps, ctx->n_wp);

    /* 加载历史 ADSB 点(ASC 均匀采样)，>1 个点则 replay 模式 */
    char *hist_json = db_adsb_list_for_sim(plan_id, SIM_MAX_HISTORY);
    int hist_n = parse_history_json(hist_json, &ctx->history);
    free(hist_json);
    ctx->history_len = hist_n;
    ctx->mode = (hist_n > 1) ? 1 : 0;

    /* 回放模式：只保留最后一次连续飞行段。
     * 计划多次启停会在 adsb_messages 中积累多段飞行数据，中间有大时间间隔
     * (停止期间)和位置跳变(每次重启从航线起点开始)。若直接用首末时间戳算
     * bar_duration_sec，时间轴会被停止间隔和多段飞行拉长到远超单次飞行时长，
     * 导致飞机在时间轴前段就飞到航线末尾，比例严重失调。
     * 解决：找到最后一个>60秒的间隔，只保留其后(最后一次飞行)的数据。 */
    if (ctx->mode == 1 && hist_n > 1) {
        int last_seg_start = 0;
        for (int i = 1; i < hist_n; i++) {
            if (ctx->history[i].ts - ctx->history[i-1].ts > 60.0)
                last_seg_start = i;
        }
        if (last_seg_start > 0) {
            int new_len = hist_n - last_seg_start;
            memmove(ctx->history, ctx->history + last_seg_start,
                    new_len * sizeof(SimPoint));
            ctx->history_len = new_len;
            hist_n = new_len;
        }
    }

    /* 回放数据完整性检查：若最后一次飞行段末点距航线终点 > 1km，
     * 说明航迹被提前停止(用户手动停止/异常中断/从中间航点重启)，
     * 回放数据的 bar_duration_sec 会短于完整航线飞行时间，导致
     * 时间轴提前结束、飞行器在航路中途消失。此时改用投影模式，
     * 确保时间轴覆盖完整航线。 */
    if (ctx->mode == 1 && hist_n > 1 && ctx->n_wp > 1) {
        SimPoint *last_pt = &ctx->history[hist_n - 1];
        double dist_to_end = gc_distance(last_pt->lat, last_pt->lon,
                                          ctx->wps[ctx->n_wp - 1].lat,
                                          ctx->wps[ctx->n_wp - 1].lon);
        if (dist_to_end > 1000.0) {
            printf("[sim] plan %d 回放数据不完整(末点距航线终点%.0fm)，改用投影模式\n",
                   plan_id, dist_to_end);
            ctx->mode = 0;
            free(ctx->history);
            ctx->history = NULL;
            ctx->history_len = 0;
            hist_n = 0;
        }
    }

    /* 预计算投影模式时段(VTOL 起飞/降落 + 巡航 + 悬停) */
    double flight_alt = d.flight_altitude > 0 ? (double)d.flight_altitude : 3000.0;
    double spd = d.flight_speed > 0 ? (double)d.flight_speed : 200.0;
    ctx->cruise_sec = spd > 0 ? ctx->route_len / spd : 0;
    ctx->hover_sec  = (ctx->hover_point_idx >= 0 && ctx->hover_duration > 0)
                      ? (double)ctx->hover_duration : 0.0;
    if (ctx->vtol_capable && flight_alt > 0) {
        double vr = ctx->vert_climb_rate > 0 ? ctx->vert_climb_rate : 5.0;
        ctx->vtol_takeoff_sec  = flight_alt / vr;
        ctx->vtol_landing_sec  = flight_alt / vr;
    } else {
        ctx->vtol_takeoff_sec  = 0;
        ctx->vtol_landing_sec  = 0;
    }
    /* 悬停距离：起点到 hover_point_idx 航点的累计距离 */
    if (ctx->hover_sec > 0 && ctx->hover_point_idx > 0 && ctx->hover_point_idx < ctx->n_wp) {
        double hd = 0;
        for (int i = 0; i < ctx->hover_point_idx; i++)
            hd += gc_distance(ctx->wps[i].lat, ctx->wps[i].lon,
                              ctx->wps[i+1].lat, ctx->wps[i+1].lon);
        ctx->hover_dist = hd;
    } else {
        ctx->hover_dist = 0;
    }

    /* 计算 bar_start_sec / bar_duration_sec */
    if (ctx->mode == 1) {
        /* replay：bar 起点用历史首点(已截取到最后一次飞行段)的当天秒数，
         * 时长=末点-首点。历史点已含 VTOL/悬停(由 track_generator 生成)。 */
        ctx->bar_start_sec = sec_of_day(ctx->history[0].ts);
        ctx->bar_duration_sec = ctx->history[hist_n - 1].ts - ctx->history[0].ts;
    } else {
        /* projection：bar 起点用 start_time 的当天秒数，
         * 时长 = VTOL起飞 + 巡航 + 悬停 + VTOL降落 */
        const char *st_str = (start_time_override && start_time_override[0])
                             ? start_time_override : d.start_time;
        time_t st_epoch = parse_datetime(st_str);
        ctx->bar_start_sec = (st_epoch >= 0) ? sec_of_day((double)st_epoch) : 0;
        ctx->bar_duration_sec = ctx->vtol_takeoff_sec + ctx->cruise_sec
                              + ctx->hover_sec + ctx->vtol_landing_sec;
    }
    /* 规范化：start_time 在昨天/明天时 barStartSec 超出 [0, DAY_S]，回零确保可见 */
    if (ctx->bar_start_sec < 0 || ctx->bar_start_sec >= SIM_DAY_S) {
        ctx->bar_start_sec = 0;
    }
    if (ctx->bar_duration_sec < 0) ctx->bar_duration_sec = 0;
    return 0;
}

/* 释放会话内所有 plans 的 history 并清空 active_alerts。
 * 调用方持有 s->mtx。 */
static void session_free_plans_locked(SimSession *s)
{
    for (int i = 0; i < s->n_plans; i++) {
        if (s->plans[i].history) {
            free(s->plans[i].history);
            s->plans[i].history = NULL;
        }
    }
    s->n_plans = 0;
    memset(s->active_alerts, 0, sizeof(s->active_alerts));
    s->n_conflicts = 0;
}

/* resolve 该会话所有计划的三类仿真告警(销毁/重置/重选时调用)。
 * 锁内快照活跃告警并清空内存状态，锁外执行 DB resolve(避免与引擎线程竞争)。 */
static void session_resolve_all_alerts(SimSession *s)
{
    /* 快照 (plan_id, type_idx) 对，锁内清空 active_alerts */
    int snap_pid[SIM_MAX_PLANS_PER_SESS * SIM_AT_COUNT];
    int snap_typ[SIM_MAX_PLANS_PER_SESS * SIM_AT_COUNT];
    int snap_n = 0;
    pthread_mutex_lock(&s->mtx);
    for (int i = 0; i < s->n_plans && snap_n < (int)(sizeof(snap_pid)/sizeof(snap_pid[0])); i++) {
        for (int t = 0; t < SIM_AT_COUNT; t++) {
            if (s->active_alerts[i][t].active) {
                snap_pid[snap_n] = s->plans[i].plan_id;
                snap_typ[snap_n] = t;
                snap_n++;
                s->active_alerts[i][t].active = 0;
            }
        }
    }
    pthread_mutex_unlock(&s->mtx);
    /* 锁外执行 DB resolve */
    for (int k = 0; k < snap_n; k++) {
        db_alert_resolve(snap_pid[k], SIM_ALERT_TYPE_NAME[snap_typ[k]]);
    }
}

/* ---------- 告警检测(500ms 周期) ---------- */

/* 告警动作(锁外执行) */
typedef struct {
    int         action;        /* 0=resolve, 1=create */
    int         plan_id;
    int         type_idx;
    int         paired_plan_id;
    char        airspace_name[128];
    int         airspace_id;
    SimPoint    pos;
} AlertAction;

/* 检测单会话告警：快照位置 → 间隔冲突 + 空域入侵 → 计算动作列表 → 应用内存状态 + 执行 DB。
 * 调用方不持有 s->mtx(本函数内部加锁)。 */
static void sim_check_session_alerts(SimSession *s)
{
    if (s->n_plans == 0) return;

    /* 1. 锁内快照：当前位置 + 旧告警状态 + plan_id/plan_name(避免锁外访问 plans[]) */
    SimPoint pos_snap[SIM_MAX_PLANS_PER_SESS];
    int      has_pos[SIM_MAX_PLANS_PER_SESS] = {0};
    int      plan_ids[SIM_MAX_PLANS_PER_SESS];
    char     plan_names[SIM_MAX_PLANS_PER_SESS][64];
    SimActiveAlert old_alerts[SIM_MAX_PLANS_PER_SESS][SIM_AT_COUNT];
    int n_plans;
    double vt;

    pthread_mutex_lock(&s->mtx);
    n_plans = s->n_plans;
    vt = s->virtual_time;
    for (int i = 0; i < n_plans; i++) {
        has_pos[i] = sim_compute_position(&s->plans[i], vt, &pos_snap[i]);
        plan_ids[i] = s->plans[i].plan_id;
        snprintf(plan_names[i], sizeof(plan_names[i]), "%s", s->plans[i].plan_name);
    }
    memcpy(old_alerts, s->active_alerts, sizeof(SimActiveAlert) * n_plans * SIM_AT_COUNT);
    pthread_mutex_unlock(&s->mtx);

    /* 2. 锁外计算目标状态(target_alerts) */
    SimActiveAlert target[SIM_MAX_PLANS_PER_SESS][SIM_AT_COUNT];
    memset(target, 0, sizeof(target));

    /* 2a. plan-vs-plan 间隔冲突：仅在 min(plan_a,plan_b) 侧写
     *     两两检查，gc_distance<10km && |Δalt|<300m */
    for (int a = 0; a < n_plans; a++) {
        if (!has_pos[a]) continue;
        for (int b = a + 1; b < n_plans; b++) {
            if (!has_pos[b]) continue;
            double dh = gc_distance(pos_snap[a].lat, pos_snap[a].lon,
                                    pos_snap[b].lat, pos_snap[b].lon);
            if (dh < SIM_CONFLICT_HORZ_M &&
                fabs(pos_snap[a].alt - pos_snap[b].alt) < SIM_CONFLICT_VERT_M) {
                /* 在 a 侧写(a<b) */
                target[a][SIM_AT_SEP_H].active = 1;
                target[a][SIM_AT_SEP_H].paired_plan_id = plan_ids[b];
                target[a][SIM_AT_SEP_H].last_seen_vt = vt;
            }
        }
    }

    /* 2b. 空域入侵：逐点调 db_airspace_check_violation(禁飞区优先) */
    for (int i = 0; i < n_plans; i++) {
        if (!has_pos[i]) continue;
        int as_id = 0;
        char as_name[128] = {0};
        int viol = db_airspace_check_violation(pos_snap[i].lat, pos_snap[i].lon,
                                               &as_id, as_name, sizeof(as_name));
        if (viol == 1) {
            target[i][SIM_AT_AIR_PROHIBITED].active = 1;
            target[i][SIM_AT_AIR_PROHIBITED].airspace_id = as_id;
            target[i][SIM_AT_AIR_PROHIBITED].last_seen_vt = vt;
            snprintf(target[i][SIM_AT_AIR_PROHIBITED].airspace_name,
                     sizeof(target[i][SIM_AT_AIR_PROHIBITED].airspace_name), "%s", as_name);
            /* 禁飞区优先：清除限飞区 */
        } else if (viol == 2) {
            target[i][SIM_AT_AIR_RESTRICTED].active = 1;
            target[i][SIM_AT_AIR_RESTRICTED].airspace_id = as_id;
            target[i][SIM_AT_AIR_RESTRICTED].last_seen_vt = vt;
            snprintf(target[i][SIM_AT_AIR_RESTRICTED].airspace_name,
                     sizeof(target[i][SIM_AT_AIR_RESTRICTED].airspace_name), "%s", as_name);
        }
    }

    /* 3. 比较 target vs old，生成动作列表 */
    AlertAction actions[SIM_MAX_PLANS_PER_SESS * SIM_AT_COUNT * 2];
    int n_actions = 0;
    for (int i = 0; i < n_plans; i++) {
        int pid = plan_ids[i];
        for (int t = 0; t < SIM_AT_COUNT; t++) {
            int was_active = old_alerts[i][t].active;
            int now_active = target[i][t].active;
            /* 状态变化判定：
             *   was=0, now=1 → create
             *   was=1, now=0 → resolve
             *   was=1, now=1 但 paired_plan_id/airspace 变化 → resolve+create
             *   was=0, now=0 → 跳过
             *   was=1, now=1 且参数相同 → 跳过(去重) */
            int changed = 0;
            if (was_active && now_active) {
                if (t == SIM_AT_SEP_H) {
                    if (old_alerts[i][t].paired_plan_id != target[i][t].paired_plan_id)
                        changed = 1;
                } else {
                    if (old_alerts[i][t].airspace_id != target[i][t].airspace_id)
                        changed = 1;
                }
            }
            if (!was_active && now_active) {
                /* create */
                actions[n_actions].action = 1;
                actions[n_actions].plan_id = pid;
                actions[n_actions].type_idx = t;
                actions[n_actions].paired_plan_id = target[i][t].paired_plan_id;
                actions[n_actions].airspace_id = target[i][t].airspace_id;
                snprintf(actions[n_actions].airspace_name,
                         sizeof(actions[n_actions].airspace_name),
                         "%s", target[i][t].airspace_name);
                actions[n_actions].pos = pos_snap[i];
                n_actions++;
            } else if (was_active && !now_active) {
                /* 宽限期检查: 高倍速下冲突可能在检测点间短暂消失，
                 * 若距上次检测到未超过宽限期，保持告警活跃不解除 */
                double grace_elapsed = vt - old_alerts[i][t].last_seen_vt;
                if (grace_elapsed < SIM_ALERT_GRACE_VT_SEC) {
                    /* 宽限期内: 保持旧告警活跃(不生成resolve动作) */
                    target[i][t].active = 1;
                    target[i][t].paired_plan_id = old_alerts[i][t].paired_plan_id;
                    target[i][t].airspace_id = old_alerts[i][t].airspace_id;
                    target[i][t].last_seen_vt = old_alerts[i][t].last_seen_vt;
                    snprintf(target[i][t].airspace_name,
                             sizeof(target[i][t].airspace_name),
                             "%s", old_alerts[i][t].airspace_name);
                } else {
                    /* 超过宽限期: 解除告警 */
                    actions[n_actions].action = 0;
                    actions[n_actions].plan_id = pid;
                    actions[n_actions].type_idx = t;
                    n_actions++;
                }
            } else if (changed) {
                /* resolve + create */
                actions[n_actions].action = 0;
                actions[n_actions].plan_id = pid;
                actions[n_actions].type_idx = t;
                n_actions++;
                actions[n_actions].action = 1;
                actions[n_actions].plan_id = pid;
                actions[n_actions].type_idx = t;
                actions[n_actions].paired_plan_id = target[i][t].paired_plan_id;
                actions[n_actions].airspace_id = target[i][t].airspace_id;
                snprintf(actions[n_actions].airspace_name,
                         sizeof(actions[n_actions].airspace_name),
                         "%s", target[i][t].airspace_name);
                actions[n_actions].pos = pos_snap[i];
                n_actions++;
            }
        }
    }

    /* 4. 锁内更新内存状态 */
    pthread_mutex_lock(&s->mtx);
    memcpy(s->active_alerts, target, sizeof(target));
    pthread_mutex_unlock(&s->mtx);

    /* 5. 锁外执行 DB 动作 */
    for (int k = 0; k < n_actions; k++) {
        AlertAction *a = &actions[k];
        if (a->action == 0) {
            db_alert_resolve(a->plan_id, SIM_ALERT_TYPE_NAME[a->type_idx]);
        } else {
            char msg[256] = {0};
            const char *tname = SIM_ALERT_TYPE_NAME[a->type_idx];
            const char *sev   = SIM_ALERT_SEVERITY[a->type_idx];
            if (a->type_idx == SIM_AT_SEP_H) {
                /* 用快照的 plan_names 查当前/对侧计划名(避免锁外访问 s->plans) */
                char cur_name[64] = {0};
                char peer_name[64] = {0};
                for (int i = 0; i < n_plans; i++) {
                    if (plan_ids[i] == a->plan_id) {
                        snprintf(cur_name, sizeof(cur_name), "%s", plan_names[i]);
                    }
                    if (plan_ids[i] == a->paired_plan_id) {
                        snprintf(peer_name, sizeof(peer_name), "%s", plan_names[i]);
                    }
                }
                snprintf(msg, sizeof(msg),
                         "仿真间隔告警: 计划[%s] 与 计划[%s] 水平间隔<10km 且高度差<300m",
                         cur_name, peer_name);
            } else {
                const char *as_desc = (a->type_idx == SIM_AT_AIR_PROHIBITED)
                                      ? "禁飞区" : "限飞区";
                char cur_name[64] = {0};
                for (int i = 0; i < n_plans; i++) {
                    if (plan_ids[i] == a->plan_id) {
                        snprintf(cur_name, sizeof(cur_name), "%s", plan_names[i]);
                        break;
                    }
                }
                snprintf(msg, sizeof(msg),
                         "仿真%s入侵告警: 计划[%s] 进入%s[%s](ID:%d)",
                         as_desc, cur_name, as_desc, a->airspace_name, a->airspace_id);
            }
            db_alert_create(a->plan_id, tname, sev, msg,
                            a->pos.lat, a->pos.lon, a->pos.alt, NULL);
        }
    }
}

/* ---------- 冲突预扫描(scanPair 移植) ---------- */

/* 扫描一对计划：时间重叠区间 30s 步长采样，合并相邻冲突段。
 * 返回写入 conflicts 的段数，-1=缓冲区不足。 */
static int sim_scan_pair(const SimPlanCtx *ca, const SimPlanCtx *cb,
                         SimConflict *out, int out_cap)
{
    double aStart = ca->bar_start_sec;
    double aEnd   = ca->bar_start_sec + ca->bar_duration_sec;
    double bStart = cb->bar_start_sec;
    double bEnd   = cb->bar_start_sec + cb->bar_duration_sec;
    double overlapStart = aStart > bStart ? aStart : bStart;
    double overlapEnd   = aEnd < bEnd ? aEnd : bEnd;
    if (overlapEnd <= overlapStart) return 0;

    int n = 0;
    SimConflict *cur = NULL;
    for (double t = overlapStart; t <= overlapEnd; t += SIM_PRESCAN_STEP_S) {
        SimPoint pa, pb;
        int hasA = sim_compute_position(ca, t, &pa);
        int hasB = sim_compute_position(cb, t, &pb);
        if (!hasA || !hasB) continue;
        double dist = gc_distance(pa.lat, pa.lon, pb.lat, pb.lon);
        double altDiff = fabs(pa.alt - pb.alt);
        int conflict = (dist < SIM_CONFLICT_HORZ_M && altDiff < SIM_CONFLICT_VERT_M);

        if (conflict) {
            if (!cur || (t - cur->end_sec) > SIM_PRESCAN_STEP_S * 1.5) {
                if (cur) n++;
                if (n >= out_cap) return -1;
                cur = &out[n];
                cur->plan_a = ca->plan_id;
                cur->plan_b = cb->plan_id;
                snprintf(cur->name_a, sizeof(cur->name_a), "%s", ca->plan_name);
                snprintf(cur->name_b, sizeof(cur->name_b), "%s", cb->plan_name);
                snprintf(cur->color_a, sizeof(cur->color_a), "%s", ca->color_hex);
                snprintf(cur->color_b, sizeof(cur->color_b), "%s", cb->color_hex);
                cur->start_sec = t;
                cur->end_sec = t + SIM_PRESCAN_STEP_S;
                cur->min_dist = dist;
                cur->min_alt_diff = altDiff;
            } else {
                cur->end_sec = t + SIM_PRESCAN_STEP_S;
                if (dist < cur->min_dist) cur->min_dist = dist;
                if (altDiff < cur->min_alt_diff) cur->min_alt_diff = altDiff;
            }
        } else {
            if (cur) { n++; cur = NULL; }
        }
    }
    if (cur) n++;
    /* 计算 duration */
    for (int i = 0; i < n; i++)
        out[i].duration_sec = out[i].end_sec - out[i].start_sec;
    return n;
}

/* ---------- 引擎线程 ---------- */

static void *sim_engine_thread(void *arg)
{
    (void)arg;
    int cycle = 0;
    while (g_engine_running) {
        double now = now_sec();

        /* 100ms 周期：推进 playing 会话的 virtual_time */
        for (int i = 0; i < SIM_MAX_SESSIONS; i++) {
            if (!g_sessions[i].in_use) continue;
            SimSession *s = &g_sessions[i];
            pthread_mutex_lock(&s->mtx);
            if (s->playing) {
                double dt = now - s->last_real_ts;
                if (dt > 0 && dt < 10.0) {  /* 防御：dt 过大跳过(调试器暂停等) */
                    s->virtual_time += dt * (double)s->speed;
                }
                if (s->virtual_time >= SIM_DAY_S) {
                    s->virtual_time = SIM_DAY_S;
                    s->playing = 0;
                }
                s->last_real_ts = now;
            }
            pthread_mutex_unlock(&s->mtx);
        }

        /* 500ms 周期(每 5 个 cycle)：告警检测 */
        if (cycle % 5 == 0) {
            for (int i = 0; i < SIM_MAX_SESSIONS; i++) {
                if (!g_sessions[i].in_use) continue;
                sim_check_session_alerts(&g_sessions[i]);
            }
        }

        /* 200ms 周期(每 2 个 cycle)：按 user_id 推送仿真状态 JSON
         * sim_session_state 内部已对 s->mtx 短暂加锁快照后释放，锁外构建 JSON，
         * 与 HTTP /api/sim/state 共用同一会话锁，无嵌套加锁，无死锁。 */
        if (cycle % 2 == 0) {
            for (int i = 0; i < SIM_MAX_SESSIONS; i++) {
                if (!g_sessions[i].in_use) continue;
                int uid = g_sessions[i].user_id;
                char *json = sim_session_state(uid);    /* caller free */
                if (json) {
                    int jlen = (int)strlen(json);
                    sim_ws_publish_state(uid, json, jlen);
                    free(json);
                }
            }
        }

        /* 60s 周期(每 600 个 cycle)：GC 超时会话 */
        if (cycle % 600 == 0) {
            time_t threshold = time(NULL) - SIM_SESSION_TIMEOUT_S;
            for (int i = 0; i < SIM_MAX_SESSIONS; i++) {
                if (!g_sessions[i].in_use) continue;
                SimSession *s = &g_sessions[i];
                if (s->last_active < threshold) {
                    /* 销毁会话 */
                    int uid = s->user_id;
                    session_resolve_all_alerts(s);
                    pthread_mutex_lock(&s->mtx);
                    session_free_plans_locked(s);
                    s->playing = 0;
                    s->virtual_time = 0;
                    s->in_use = 0;
                    pthread_mutex_unlock(&s->mtx);
                    sim_ws_clear_user(uid);   /* 清理该用户的 WS 缓冲，避免新连接拿到过期状态 */
                    printf("[sim] GC 回收超时会话 user_id=%d\n", uid);
                }
            }
        }

        cycle++;
        usleep(100 * 1000);  /* 100ms */
    }
    return NULL;
}

/* ---------- 公开 API ---------- */

int sim_engine_start(void)
{
    if (g_engine_running) return 0;
    /* 重启兜底：清理可能残留的仿真活跃告警 */
    int n = db_alert_resolve_all_sim_active();
    if (n > 0) printf("[sim] 重启清理 %d 条残留仿真告警\n", n);

    g_engine_running = 1;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_JOINABLE);
    int r = pthread_create(&g_engine_tid, &attr, sim_engine_thread, NULL);
    pthread_attr_destroy(&attr);
    if (r != 0) { g_engine_running = 0; return -1; }
    printf("[sim] 仿真引擎线程已启动 (间隔<%.0fm 垂直<%.0fm GC>%ds)\n",
           SIM_CONFLICT_HORZ_M, SIM_CONFLICT_VERT_M, SIM_SESSION_TIMEOUT_S);
    return 0;
}

void sim_engine_stop(void)
{
    g_engine_running = 0;
    if (g_engine_tid) {
        pthread_join(g_engine_tid, NULL);
        g_engine_tid = 0;
    }
    /* 销毁所有会话：resolve 告警 + free history */
    for (int i = 0; i < SIM_MAX_SESSIONS; i++) {
        if (!g_sessions[i].in_use) continue;
        SimSession *s = &g_sessions[i];
        session_resolve_all_alerts(s);
        pthread_mutex_lock(&s->mtx);
        session_free_plans_locked(s);
        s->in_use = 0;
        pthread_mutex_unlock(&s->mtx);
    }
}

int sim_session_select(int user_id, const SimSelectItem *items, int n_items)
{
    if (n_items < 0) n_items = 0;
    if (n_items > SIM_MAX_PLANS_PER_SESS) return -2;

    pthread_mutex_lock(&g_sessions_mtx);
    int idx = session_find_or_create(user_id);
    pthread_mutex_unlock(&g_sessions_mtx);
    if (idx < 0) return -1;
    SimSession *s = &g_sessions[idx];

    /* 先 resolve 旧告警 + free 旧 history(锁外做 DB) */
    session_resolve_all_alerts(s);

    pthread_mutex_lock(&s->mtx);
    session_free_plans_locked(s);
    s->n_conflicts = 0;
    s->playing = 0;
    s->virtual_time = 0;
    pthread_mutex_unlock(&s->mtx);

    /* 锁外构建每个 plan 的 ctx(做 DB 查询) */
    int ok = 0;
    for (int i = 0; i < n_items; i++) {
        SimPlanCtx ctx;
        const char *st_override = (items[i].start_time[0]) ? items[i].start_time : NULL;
        if (sim_build_plan_ctx(items[i].plan_id, st_override, i, &ctx) != 0) {
            fprintf(stderr, "[sim] 构建 plan %d 上下文失败，跳过\n", items[i].plan_id);
            continue;
        }
        pthread_mutex_lock(&s->mtx);
        if (s->n_plans < SIM_MAX_PLANS_PER_SESS) {
            s->plans[s->n_plans++] = ctx;
            ok++;
        } else {
            /* 超限：释放已分配的 history */
            if (ctx.history) free(ctx.history);
        }
        pthread_mutex_unlock(&s->mtx);
    }

    s->last_active = time(NULL);
    printf("[sim] user=%d select %d/%d plans\n", user_id, ok, n_items);
    return 0;
}

void sim_session_play(int user_id, int speed)
{
    pthread_mutex_lock(&g_sessions_mtx);
    int idx = session_find(user_id);
    pthread_mutex_unlock(&g_sessions_mtx);
    if (idx < 0) return;
    SimSession *s = &g_sessions[idx];
    pthread_mutex_lock(&s->mtx);
    s->playing = 1;
    if (speed > 0) s->speed = speed;
    /* 到达终点时按播放：从头开始 */
    if (s->virtual_time >= SIM_DAY_S) s->virtual_time = 0;
    /* 若当前时刻早于所有计划起点，跳到最早起点，避免播放后长时间无飞机。
     * bar_start_sec 由 sec_of_day 算出(如02:54=10490s)，vt 从0推进到起点
     * 期间 sim_compute_position 的 p<0 返回无位置，用户感觉"播放没反应"。 */
    if (s->n_plans > 0) {
        double min_start = SIM_DAY_S;
        for (int i = 0; i < s->n_plans; i++)
            if (s->plans[i].bar_start_sec < min_start)
                min_start = s->plans[i].bar_start_sec;
        if (s->virtual_time < min_start)
            s->virtual_time = min_start;
    }
    s->last_real_ts = now_sec();
    s->last_active = time(NULL);
    pthread_mutex_unlock(&s->mtx);
}

void sim_session_pause(int user_id)
{
    pthread_mutex_lock(&g_sessions_mtx);
    int idx = session_find(user_id);
    pthread_mutex_unlock(&g_sessions_mtx);
    if (idx < 0) return;
    SimSession *s = &g_sessions[idx];
    pthread_mutex_lock(&s->mtx);
    s->playing = 0;
    s->last_active = time(NULL);
    pthread_mutex_unlock(&s->mtx);
}

void sim_session_reset(int user_id)
{
    pthread_mutex_lock(&g_sessions_mtx);
    int idx = session_find(user_id);
    pthread_mutex_unlock(&g_sessions_mtx);
    if (idx < 0) return;
    SimSession *s = &g_sessions[idx];
    /* resolve 所有仿真告警 */
    session_resolve_all_alerts(s);
    pthread_mutex_lock(&s->mtx);
    s->playing = 0;
    s->virtual_time = 0;
    memset(s->active_alerts, 0, sizeof(s->active_alerts));
    s->last_active = time(NULL);
    pthread_mutex_unlock(&s->mtx);
}

void sim_session_seek(int user_id, double vt)
{
    pthread_mutex_lock(&g_sessions_mtx);
    int idx = session_find(user_id);
    pthread_mutex_unlock(&g_sessions_mtx);
    if (idx < 0) return;
    SimSession *s = &g_sessions[idx];
    pthread_mutex_lock(&s->mtx);
    if (vt < 0) vt = 0;
    if (vt > SIM_DAY_S) vt = SIM_DAY_S;
    s->virtual_time = vt;
    s->last_active = time(NULL);
    pthread_mutex_unlock(&s->mtx);
}

void sim_session_set_speed(int user_id, int speed)
{
    pthread_mutex_lock(&g_sessions_mtx);
    int idx = session_find(user_id);
    pthread_mutex_unlock(&g_sessions_mtx);
    if (idx < 0) return;
    SimSession *s = &g_sessions[idx];
    pthread_mutex_lock(&s->mtx);
    s->speed = speed > 0 ? speed : 1;
    s->last_real_ts = now_sec();
    s->last_active = time(NULL);
    pthread_mutex_unlock(&s->mtx);
}

void sim_session_clear(int user_id)
{
    pthread_mutex_lock(&g_sessions_mtx);
    int idx = session_find(user_id);
    pthread_mutex_unlock(&g_sessions_mtx);
    if (idx < 0) return;
    SimSession *s = &g_sessions[idx];
    session_resolve_all_alerts(s);
    pthread_mutex_lock(&s->mtx);
    session_free_plans_locked(s);
    s->playing = 0;
    s->virtual_time = 0;
    s->in_use = 0;
    pthread_mutex_unlock(&s->mtx);
    sim_ws_clear_user(user_id);   /* 清理该用户的 WS 缓冲 */
    printf("[sim] user=%d 会话已销毁\n", user_id);
}

/* 计算从航线起点到 wp_idx 航点的累计距离(米) */
static double route_dist_to_wp(const Waypoint *wps, int n_wp, int wp_idx)
{
    if (wp_idx <= 0 || wp_idx >= n_wp) return 0;
    double d = 0;
    for (int i = 0; i < wp_idx && i < n_wp - 1; i++) {
        d += gc_distance(wps[i].lat, wps[i].lon, wps[i+1].lat, wps[i+1].lon);
    }
    return d;
}

int sim_session_dispatch(int user_id, int plan_id, int cmd,
                         double speed_kmh, double alt_m,
                         double hold_sec, int wp_idx, double heading)
{
    pthread_mutex_lock(&g_sessions_mtx);
    int idx = session_find(user_id);
    pthread_mutex_unlock(&g_sessions_mtx);
    if (idx < 0) return -1;
    SimSession *s = &g_sessions[idx];

    pthread_mutex_lock(&s->mtx);
    /* 查找计划 */
    int pidx = -1;
    for (int i = 0; i < s->n_plans; i++) {
        if (s->plans[i].plan_id == plan_id) { pidx = i; break; }
    }
    if (pidx < 0) {
        pthread_mutex_unlock(&s->mtx);
        return -2;
    }
    SimPlanCtx *p = &s->plans[pidx];
    double vt = s->virtual_time;

    /* 注意：事件型调度(HOLD/DIRECT/HEADING)的清除放在各 case 内部
     * sim_compute_position 之后，否则会先清除旧调度导致取到的
     * 当前位置退回航线位置，而非航向飞行中的真实位置。 */
    p->disp_note[0] = '\0';

    switch (cmd) {
    case SIM_DISP_CANCEL:
        /* 取消所有调度，恢复原计划 */
        p->disp_terminated = 0;
        p->disp_speed_kmh = 0;
        p->disp_alt_m = 0;
        p->disp_hold_vt = 0;
        p->disp_hold_sec = 0;
        p->disp_direct_vt = 0;
        p->disp_direct_wp = -1;
        p->disp_heading_vt = 0;
        snprintf(p->disp_note, sizeof(p->disp_note), "已取消调度");
        printf("[sim] user=%d plan=%d 调度取消\n", user_id, plan_id);
        break;

    case SIM_DISP_SPEED:
        if (speed_kmh <= 0) {
            pthread_mutex_unlock(&s->mtx);
            return -3;
        }
        p->disp_speed_kmh = speed_kmh / 3.6;  /* km/h -> m/s */
        snprintf(p->disp_note, sizeof(p->disp_note), "调速至 %.0f km/h", speed_kmh);
        printf("[sim] user=%d plan=%d 调速 %.0f km/h\n", user_id, plan_id, speed_kmh);
        break;

    case SIM_DISP_ALT:
        if (alt_m <= 0) {
            pthread_mutex_unlock(&s->mtx);
            return -3;
        }
        p->disp_alt_m = alt_m;
        snprintf(p->disp_note, sizeof(p->disp_note), "调高度至 %.0f m", alt_m);
        printf("[sim] user=%d plan=%d 调高度 %.0f m\n", user_id, plan_id, alt_m);
        break;

    case SIM_DISP_HOLD:
        if (hold_sec <= 0) hold_sec = 60;
        /* 计算当前位置作为等待点(保留旧调度状态以获取真实位置) */
        {
            SimPoint cur;
            if (sim_compute_position(p, vt, &cur)) {
                /* 取到真实位置后清除旧事件调度 */
                p->disp_direct_vt = 0; p->disp_direct_wp = -1;
                p->disp_heading_vt = 0;
                p->disp_hold_vt = vt;
                p->disp_hold_sec = hold_sec;
                p->disp_hold_lat = cur.lat;
                p->disp_hold_lon = cur.lon;
                snprintf(p->disp_note, sizeof(p->disp_note), "原地等待 %.0f 秒", hold_sec);
                printf("[sim] user=%d plan=%d 原地等待 %.0fs @(%.4f,%.4f)\n",
                       user_id, plan_id, hold_sec, cur.lat, cur.lon);
            } else {
                pthread_mutex_unlock(&s->mtx);
                return -3;  /* 当前无位置(还没起飞或已结束) */
            }
        }
        break;

    case SIM_DISP_DIRECT_TO_WP:
        if (wp_idx < 0 || wp_idx >= p->n_wp) {
            pthread_mutex_unlock(&s->mtx);
            return -3;
        }
        /* 计算当前位置作为直飞起点(保留旧调度状态以获取真实位置) */
        {
            SimPoint cur;
            if (sim_compute_position(p, vt, &cur)) {
                /* 取到真实位置后清除旧事件调度 */
                p->disp_hold_vt = 0; p->disp_hold_sec = 0;
                p->disp_heading_vt = 0;
                p->disp_direct_vt = vt;
                p->disp_direct_wp = wp_idx;
                p->disp_direct_from_lat = cur.lat;
                p->disp_direct_from_lon = cur.lon;
                p->disp_direct_total = gc_distance(cur.lat, cur.lon,
                                                   p->wps[wp_idx].lat, p->wps[wp_idx].lon);
                p->disp_direct_route_d = route_dist_to_wp(p->wps, p->n_wp, wp_idx);
                snprintf(p->disp_note, sizeof(p->disp_note), "直飞航点 %d", wp_idx);
                printf("[sim] user=%d plan=%d 直飞航点 %d(%.0fm)\n",
                       user_id, plan_id, wp_idx, p->disp_direct_total);
            } else {
                pthread_mutex_unlock(&s->mtx);
                return -3;
            }
        }
        break;

    case SIM_DISP_TERMINATE:
        p->disp_terminated = 1;
        p->disp_speed_kmh = 0;
        p->disp_alt_m = 0;
        snprintf(p->disp_note, sizeof(p->disp_note), "已终止");
        printf("[sim] user=%d plan=%d 终止飞行\n", user_id, plan_id);
        break;

    case SIM_DISP_HEADING:
        if (heading < 0 || heading > 359) {
            pthread_mutex_unlock(&s->mtx);
            return -3;
        }
        /* 计算当前位置作为航向飞行起点(保留旧调度状态以获取真实位置) */
        {
            SimPoint cur;
            if (sim_compute_position(p, vt, &cur)) {
                /* 取到真实位置后清除旧事件调度 */
                p->disp_hold_vt = 0; p->disp_hold_sec = 0;
                p->disp_direct_vt = 0; p->disp_direct_wp = -1;
                p->disp_heading_vt = vt;
                p->disp_heading_val = heading;
                p->disp_heading_from_lat = cur.lat;
                p->disp_heading_from_lon = cur.lon;
                snprintf(p->disp_note, sizeof(p->disp_note), "按航向 %.0f° 飞行", heading);
                printf("[sim] user=%d plan=%d 按航向 %.0f° @(%.4f,%.4f)\n",
                       user_id, plan_id, heading, cur.lat, cur.lon);
            } else {
                pthread_mutex_unlock(&s->mtx);
                return -3;  /* 当前无位置(还没起飞或已结束) */
            }
        }
        break;

    default:
        pthread_mutex_unlock(&s->mtx);
        return -3;
    }

    s->last_active = time(NULL);
    pthread_mutex_unlock(&s->mtx);
    return 0;
}

char *sim_session_prescan(int user_id)
{
    pthread_mutex_lock(&g_sessions_mtx);
    int idx = session_find(user_id);
    pthread_mutex_unlock(&g_sessions_mtx);
    if (idx < 0) return strdup("[]");
    SimSession *s = &g_sessions[idx];

    /* 快照 plans(浅拷贝足够：wps 在栈上，history 指针只读) */
    SimPlanCtx snap[SIM_MAX_PLANS_PER_SESS];
    int n;
    pthread_mutex_lock(&s->mtx);
    n = s->n_plans;
    memcpy(snap, s->plans, sizeof(SimPlanCtx) * n);
    pthread_mutex_unlock(&s->mtx);

    /* 锁外扫描两两组合 */
    SimConflict results[SIM_MAX_CONFLICTS];
    int n_res = 0;
    for (int i = 0; i < n && n_res < SIM_MAX_CONFLICTS; i++) {
        for (int j = i + 1; j < n; j++) {
            SimConflict buf[32];
            int m = sim_scan_pair(&snap[i], &snap[j], buf, 32);
            if (m < 0) continue;
            for (int k = 0; k < m && n_res < SIM_MAX_CONFLICTS; k++) {
                results[n_res++] = buf[k];
            }
        }
    }

    /* 写回 session.conflicts(供 state 输出) */
    pthread_mutex_lock(&s->mtx);
    s->n_conflicts = n_res < SIM_MAX_CONFLICTS ? n_res : SIM_MAX_CONFLICTS;
    memcpy(s->conflicts, results, sizeof(SimConflict) * s->n_conflicts);
    pthread_mutex_unlock(&s->mtx);

    /* 构建 JSON */
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < n_res; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "planA", results[i].plan_a);
        cJSON_AddNumberToObject(o, "planB", results[i].plan_b);
        cJSON_AddStringToObject(o, "nameA", results[i].name_a);
        cJSON_AddStringToObject(o, "nameB", results[i].name_b);
        cJSON_AddStringToObject(o, "colorA", results[i].color_a);
        cJSON_AddStringToObject(o, "colorB", results[i].color_b);
        cJSON_AddNumberToObject(o, "startSec", results[i].start_sec);
        cJSON_AddNumberToObject(o, "endSec", results[i].end_sec);
        cJSON_AddNumberToObject(o, "minDist", results[i].min_dist);
        cJSON_AddNumberToObject(o, "minAltDiff", results[i].min_alt_diff);
        cJSON_AddNumberToObject(o, "durationSec", results[i].duration_sec);
        cJSON_AddItemToArray(arr, o);
    }
    char *out = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    s->last_active = time(NULL);
    return out;
}

char *sim_session_state(int user_id)
{
    pthread_mutex_lock(&g_sessions_mtx);
    int idx = session_find(user_id);
    pthread_mutex_unlock(&g_sessions_mtx);
    if (idx < 0) {
        /* 无会话：返回空状态 */
        cJSON *root = cJSON_CreateObject();
        cJSON_AddNumberToObject(root, "virtual_time", 0);
        cJSON_AddBoolToObject(root, "playing", 0);
        cJSON_AddNumberToObject(root, "speed", 4);
        cJSON_AddItemToObject(root, "display_tracks", cJSON_CreateArray());
        cJSON_AddItemToObject(root, "plan_bars", cJSON_CreateArray());
        cJSON_AddItemToObject(root, "conflicts", cJSON_CreateArray());
        cJSON_AddItemToObject(root, "alert_plan_ids", cJSON_CreateArray());
        cJSON_AddItemToObject(root, "alerts", cJSON_CreateArray());
        char *out = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        return out;
    }
    SimSession *s = &g_sessions[idx];

    /* 锁内快照全部状态 */
    SimPlanCtx plans_snap[SIM_MAX_PLANS_PER_SESS];
    SimConflict conf_snap[SIM_MAX_CONFLICTS];
    SimActiveAlert alerts_snap[SIM_MAX_PLANS_PER_SESS][SIM_AT_COUNT];
    int n_plans, n_conf, playing, speed;
    double vt;

    pthread_mutex_lock(&s->mtx);
    n_plans = s->n_plans;
    n_conf  = s->n_conflicts;
    playing = s->playing;
    speed   = s->speed;
    vt      = s->virtual_time;
    memcpy(plans_snap, s->plans, sizeof(SimPlanCtx) * n_plans);
    memcpy(conf_snap,  s->conflicts, sizeof(SimConflict) * n_conf);
    memcpy(alerts_snap, s->active_alerts, sizeof(SimActiveAlert) * n_plans * SIM_AT_COUNT);
    pthread_mutex_unlock(&s->mtx);

    /* 锁外构建 JSON */
    /* 1. display_tracks */
    cJSON *tracks = cJSON_CreateArray();
    for (int i = 0; i < n_plans; i++) {
        SimPoint pos;
        int has = sim_compute_position(&plans_snap[i], vt, &pos);
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "plan_id", plans_snap[i].plan_id);
        cJSON_AddStringToObject(o, "callsign", plans_snap[i].callsign);
        cJSON_AddStringToObject(o, "icao24", plans_snap[i].icao24);
        cJSON_AddStringToObject(o, "aircraft_category", plans_snap[i].aircraft_category);
        cJSON_AddNumberToObject(o, "route_id", plans_snap[i].route_id);
        cJSON *pts = cJSON_CreateArray();
        if (has) {
            cJSON *p = cJSON_CreateObject();
            cJSON_AddNumberToObject(p, "lat", pos.lat);
            cJSON_AddNumberToObject(p, "lon", pos.lon);
            cJSON_AddNumberToObject(p, "alt", pos.alt);
            cJSON_AddNumberToObject(p, "vel", pos.vel);
            cJSON_AddNumberToObject(p, "heading", pos.heading);
            cJSON_AddNumberToObject(p, "ts", pos.ts);
            cJSON_AddItemToArray(pts, p);
        }
        cJSON_AddItemToObject(o, "points", pts);
        /* 调度状态 */
        cJSON *disp = cJSON_CreateObject();
        cJSON_AddBoolToObject(disp, "terminated", plans_snap[i].disp_terminated ? 1 : 0);
        cJSON_AddNumberToObject(disp, "speed_kmh", plans_snap[i].disp_speed_kmh > 0
                              ? plans_snap[i].disp_speed_kmh * 3.6 : 0);
        cJSON_AddNumberToObject(disp, "alt_m", plans_snap[i].disp_alt_m);
        cJSON_AddNumberToObject(disp, "hold_sec", plans_snap[i].disp_hold_sec);
        cJSON_AddNumberToObject(disp, "hold_remain", 0);
        if (plans_snap[i].disp_hold_sec > 0 && plans_snap[i].disp_hold_vt > 0) {
            double remain = plans_snap[i].disp_hold_vt + plans_snap[i].disp_hold_sec - vt;
            if (remain < 0) remain = 0;
            cJSON_AddNumberToObject(disp, "hold_remain", remain);
        }
        cJSON_AddNumberToObject(disp, "direct_wp", plans_snap[i].disp_direct_wp);
        cJSON_AddStringToObject(disp, "note", plans_snap[i].disp_note[0]
                              ? plans_snap[i].disp_note : "");
        cJSON_AddItemToObject(o, "dispatch", disp);
        cJSON_AddItemToArray(tracks, o);
    }

    /* 2. plan_bars */
    cJSON *bars = cJSON_CreateArray();
    for (int i = 0; i < n_plans; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "planId", plans_snap[i].plan_id);
        cJSON_AddStringToObject(o, "name", plans_snap[i].plan_name);
        cJSON_AddStringToObject(o, "color", plans_snap[i].color_hex);
        cJSON_AddNumberToObject(o, "startSec", plans_snap[i].bar_start_sec);
        cJSON_AddNumberToObject(o, "durationSec", plans_snap[i].bar_duration_sec);
        cJSON_AddItemToArray(bars, o);
    }

    /* 3. conflicts */
    cJSON *confs = cJSON_CreateArray();
    for (int i = 0; i < n_conf; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "planA", conf_snap[i].plan_a);
        cJSON_AddNumberToObject(o, "planB", conf_snap[i].plan_b);
        cJSON_AddStringToObject(o, "nameA", conf_snap[i].name_a);
        cJSON_AddStringToObject(o, "nameB", conf_snap[i].name_b);
        cJSON_AddStringToObject(o, "colorA", conf_snap[i].color_a);
        cJSON_AddStringToObject(o, "colorB", conf_snap[i].color_b);
        cJSON_AddNumberToObject(o, "startSec", conf_snap[i].start_sec);
        cJSON_AddNumberToObject(o, "endSec", conf_snap[i].end_sec);
        cJSON_AddNumberToObject(o, "minDist", conf_snap[i].min_dist);
        cJSON_AddNumberToObject(o, "minAltDiff", conf_snap[i].min_alt_diff);
        cJSON_AddNumberToObject(o, "durationSec", conf_snap[i].duration_sec);
        cJSON_AddItemToArray(confs, o);
    }

    /* 4. alert_plan_ids：包含冲突对两侧 + 空域入侵的 plan_id */
    cJSON *alert_ids = cJSON_CreateArray();
    /* 当前时刻处于冲突段的两侧 plan_id */
    for (int i = 0; i < n_conf; i++) {
        if (vt >= conf_snap[i].start_sec && vt <= conf_snap[i].end_sec) {
            cJSON_AddItemToArray(alert_ids, cJSON_CreateNumber(conf_snap[i].plan_a));
            cJSON_AddItemToArray(alert_ids, cJSON_CreateNumber(conf_snap[i].plan_b));
        }
    }
    /* 有活跃告警的 plan_id */
    for (int i = 0; i < n_plans; i++) {
        for (int t = 0; t < SIM_AT_COUNT; t++) {
            if (alerts_snap[i][t].active) {
                cJSON_AddItemToArray(alert_ids, cJSON_CreateNumber(plans_snap[i].plan_id));
                break;
            }
        }
    }

    /* 5. alerts: 活跃仿真告警详情(供前端显示告警消息)
     *   来源1: active_alerts — 实时检测(500ms周期)，高倍速下可能漏检
     *   来源2: 冲突段(conflicts) — 预扫描结果，vt落在段内时补充告警
     *   合并去重: 同一 plan_id 的 sep_horizontal 只保留一条 */
    cJSON *alerts_arr = cJSON_CreateArray();
    /* 记录已有 sep_h 告警的 plan_id，避免冲突段重复添加 */
    int sep_h_listed[SIM_MAX_PLANS_PER_SESS];
    int n_sep_h_listed = 0;
    for (int i = 0; i < n_plans; i++) {
        for (int t = 0; t < SIM_AT_COUNT; t++) {
            if (!alerts_snap[i][t].active) continue;
            cJSON *a = cJSON_CreateObject();
            cJSON_AddNumberToObject(a, "plan_id", plans_snap[i].plan_id);
            cJSON_AddStringToObject(a, "plan_name", plans_snap[i].plan_name);
            cJSON_AddStringToObject(a, "type", SIM_ALERT_TYPE_NAME[t]);
            cJSON_AddStringToObject(a, "severity", SIM_ALERT_SEVERITY[t]);
            /* 构建告警消息文本 */
            char msg[256] = {0};
            if (t == SIM_AT_SEP_H) {
                char peer_name[64] = {0};
                for (int j = 0; j < n_plans; j++) {
                    if (plans_snap[j].plan_id == alerts_snap[i][t].paired_plan_id) {
                        snprintf(peer_name, sizeof(peer_name), "%s", plans_snap[j].plan_name);
                        break;
                    }
                }
                snprintf(msg, sizeof(msg),
                         "仿真间隔告警: 计划[%s] 与 计划[%s] 水平间隔<10km 且高度差<300m",
                         plans_snap[i].plan_name, peer_name);
                sep_h_listed[n_sep_h_listed++] = plans_snap[i].plan_id;
            } else {
                const char *as_desc = (t == SIM_AT_AIR_PROHIBITED) ? "禁飞区" : "限飞区";
                snprintf(msg, sizeof(msg),
                         "仿真%s入侵告警: 计划[%s] 进入%s[%s]",
                         as_desc, plans_snap[i].plan_name, as_desc,
                         alerts_snap[i][t].airspace_name);
            }
            cJSON_AddStringToObject(a, "message", msg);
            if (t == SIM_AT_SEP_H) {
                cJSON_AddNumberToObject(a, "paired_plan_id", alerts_snap[i][t].paired_plan_id);
            } else {
                cJSON_AddNumberToObject(a, "airspace_id", alerts_snap[i][t].airspace_id);
            }
            cJSON_AddItemToArray(alerts_arr, a);
        }
    }

    /* 来源2: vt 落在冲突段内时，补充间隔告警(弥补高倍速下实时检测漏检) */
    for (int i = 0; i < n_conf; i++) {
        if (vt < conf_snap[i].start_sec || vt > conf_snap[i].end_sec) continue;
        /* 去重: plan_a 已有 sep_h 告警则跳过 */
        int already = 0;
        for (int k = 0; k < n_sep_h_listed; k++) {
            if (sep_h_listed[k] == conf_snap[i].plan_a) { already = 1; break; }
        }
        if (already) continue;
        cJSON *a = cJSON_CreateObject();
        cJSON_AddNumberToObject(a, "plan_id", conf_snap[i].plan_a);
        cJSON_AddStringToObject(a, "plan_name", conf_snap[i].name_a);
        cJSON_AddStringToObject(a, "type", "sep_horizontal");
        cJSON_AddStringToObject(a, "severity", "critical");
        char msg[256] = {0};
        snprintf(msg, sizeof(msg),
                 "仿真间隔告警: 计划[%s] 与 计划[%s] 水平间隔<10km 且高度差<300m",
                 conf_snap[i].name_a, conf_snap[i].name_b);
        cJSON_AddStringToObject(a, "message", msg);
        cJSON_AddNumberToObject(a, "paired_plan_id", conf_snap[i].plan_b);
        cJSON_AddItemToArray(alerts_arr, a);
        sep_h_listed[n_sep_h_listed++] = conf_snap[i].plan_a;
    }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "virtual_time", vt);
    cJSON_AddBoolToObject(root, "playing", playing);
    cJSON_AddNumberToObject(root, "speed", speed);
    cJSON_AddItemToObject(root, "display_tracks", tracks);
    cJSON_AddItemToObject(root, "plan_bars", bars);
    cJSON_AddItemToObject(root, "conflicts", confs);
    cJSON_AddItemToObject(root, "alert_plan_ids", alert_ids);
    cJSON_AddItemToObject(root, "alerts", alerts_arr);

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    s->last_active = time(NULL);
    return out;
}
