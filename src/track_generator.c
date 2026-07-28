/* track_generator.c —— 根据飞行计划+航线+飞行器生成航迹并发布 */

#define _GNU_SOURCE
#include "track_generator.h"
#include "adsb_codec.h"
#include "database.h"
#include "config.h"
#include "mqtt_client.h"
#include "websocket_server.h"
#include "alerts.h"
#include "geo_shared.h"

#include <cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#define MAX_WAYPOINTS 256

extern AppConfig g_config;

/* 运行中的飞行计划标志，用于取消 */
static int        g_running[MAX_WAYPOINTS * 8];  /* 简单实现，按 plan_id 索引（plan_id 较小时） */
static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    int plan_id;
    Waypoint wps[MAX_WAYPOINTS];
    int n_wp;
    char icao24[16];
    char callsign[32];
    int  flight_altitude; /* 飞行计划指定高度(米) */
    int  flight_speed;    /* 飞行计划指定速度(m/s) */
    /* 性能参数(来自飞行器表) */
    double climb_rate;      /* 爬升率 m/s */
    double descent_rate;    /* 下降率 m/s */
    double vert_climb_rate; /* VTOL 垂直爬升率 m/s */
    int    vtol_capable;    /* 是否支持垂直起降 */
    /* 旋翼悬停(计划级触发) */
    int    hover_point_idx; /* 悬停航点序号(0-based，-1=不悬停) */
    int    hover_duration;  /* 悬停时长(秒) */
} TrackCtx;

/* 发射一个 1Hz 采样点并执行 DB/MQTT/WS/告警 + 时间对齐 sleep。
 * 返回 1=已被取消(调用方应 goto done)，0=正常继续。
 * 封装起飞/巡航/降落/悬停四阶段的公共逻辑，避免重复代码。 */
static int emit_track_point(TrackCtx *ctx,
                            double lat, double lon, double alt,
                            double vel, double hdg, double vrate,
                            int *point_idx, struct timespec *t0,
                            double interval_s,
                            double *last_lat, double *last_lon, double *last_alt)
{
    int plan_id = ctx->plan_id;

    /* 检查是否被取消 */
    pthread_mutex_lock(&g_mtx);
    int run = (plan_id < (int)(sizeof(g_running)/sizeof(g_running[0]))) ?
              g_running[plan_id] : 1;
    pthread_mutex_unlock(&g_mtx);
    if (!run) return 1;

    AdsbMessage m = {0};
    m.flight_plan_id = plan_id;
    snprintf(m.icao24, sizeof(m.icao24), "%s", ctx->icao24);
    snprintf(m.callsign, sizeof(m.callsign), "%s", ctx->callsign);
    m.lat = lat;
    m.lon = lon;
    m.alt = alt;
    m.vel = vel;
    m.heading = hdg;
    m.vrate = vrate;
    m.ts = (double)time(NULL);

    /* CAT21 v2.6 二进制报文: 编码为 hex, 存入 DB 原始报文字段,
     * 通过 MQTT 和 WebSocket 广播原始 hex */
    char *hex = cat21_to_hex(&m);
    db_adsb_insert(plan_id, m.icao24, m.callsign, m.lat, m.lon, m.alt,
                   m.vel, m.heading, m.vrate, m.ts, hex, "send");
    mqtt_publish(hex);
    websocket_broadcast(hex);
    free(hex);

    /* 注册位置 + 单航迹告警检测(偏离/超速/过高/低空) */
    alerts_update_position(plan_id, ctx->callsign, ctx->icao24, m.lat, m.lon,
                           m.alt, m.vel, m.ts, ctx->flight_altitude, ctx->flight_speed,
                           ctx->wps, ctx->n_wp);
    alert_check_track(plan_id, m.lat, m.lon, m.alt, m.vel,
                      m.vrate,
                      ctx->flight_altitude, ctx->flight_speed,
                      ctx->wps, ctx->n_wp);
    *last_lat = m.lat; *last_lon = m.lon; *last_alt = m.alt;

    /* 绝对时间对齐：sleep 到第 point_idx 个采样点的目标时刻，
     * 扣除本点处理耗时，保证相邻点间隔严格 = interval_s(默认1秒)。
     * 若处理耗时超过 interval_s(sleep_s<=0)，立即发下一个点不等待。 */
    (*point_idx)++;
    double target = *point_idx * interval_s;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    double elapsed = (double)(now.tv_sec - t0->tv_sec)
                   + (double)(now.tv_nsec - t0->tv_nsec) / 1e9;
    double sleep_s = target - elapsed;
    if (sleep_s > 0) {
        usleep((useconds_t)(sleep_s * 1000000));
    }
    return 0;
}

static void *track_thread(void *arg)
{
    TrackCtx *ctx = (TrackCtx *)arg;
    int plan_id = ctx->plan_id;

    /* 标记运行中 */
    pthread_mutex_lock(&g_mtx);
    if (plan_id < (int)(sizeof(g_running)/sizeof(g_running[0])))
        g_running[plan_id] = 1;
    pthread_mutex_unlock(&g_mtx);

    db_plan_update_status(plan_id, "running");

    double interval_s = g_config.track_interval_ms / 1000.0;
    /* 使用飞行计划指定的速度(m/s)，不再用飞行器最大速度 */
    double speed_ms = ctx->flight_speed > 0 ? (double)ctx->flight_speed : 200.0;
    /* 使用飞行计划指定的高度(米)覆盖航点默认高度 */
    double flight_alt = ctx->flight_altitude > 0 ? (double)ctx->flight_altitude : 3000.0;
    /* 记录最后航迹点，供停止/终止时触发中断告警 */
    double last_lat = 0, last_lon = 0, last_alt = 0;

    /* 基于绝对时间对齐的 1Hz 采样基准点 */
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int point_idx = 0;

    /* 高度剖面参数(固定翼用 climb_rate/descent_rate，VTOL 返回恒高) */
    AltProfileParams alt_params = {
        ctx->climb_rate, ctx->descent_rate, ctx->vtol_capable
    };

    if (ctx->n_wp < 2) {
        /* 单点：原地生成一个点 */
        if (emit_track_point(ctx, ctx->wps[0].lat, ctx->wps[0].lon, flight_alt,
                             speed_ms, 0, 0, &point_idx, &t0, interval_s,
                             &last_lat, &last_lon, &last_alt))
            goto done;
    } else {
        /* 预计算航线总长，用于高度剖面(爬升→巡航→下降) */
        double total_dist = 0;
        for (int i = 0; i < ctx->n_wp - 1; i++)
            total_dist += gc_distance(ctx->wps[i].lat, ctx->wps[i].lon,
                                       ctx->wps[i+1].lat, ctx->wps[i+1].lon);
        double acc_dist = 0;  /* 累计已飞行距离(米) */

        /* === 阶段1：VTOL 垂直起飞(仅 vtol_capable，在 wps[0] 原地爬升) === */
        if (ctx->vtol_capable && flight_alt > 0) {
            double vr = ctx->vert_climb_rate > 0 ? ctx->vert_climb_rate : 5.0;
            int takeoff_steps = (int)((flight_alt / vr) / interval_s);
            if (takeoff_steps < 1) takeoff_steps = 1;
            for (int s = 0; s <= takeoff_steps; s++) {
                double f = (double)s / takeoff_steps;
                double alt = flight_alt * f;
                if (emit_track_point(ctx, ctx->wps[0].lat, ctx->wps[0].lon, alt,
                                     0.0, 0.0, vr, &point_idx, &t0, interval_s,
                                     &last_lat, &last_lon, &last_alt))
                    goto done;
            }
        }

        /* === 阶段2：巡航段(逐段直线插值) + 阶段3：悬停 === */
        for (int seg = 0; seg < ctx->n_wp - 1; seg++) {
            Waypoint *a = &ctx->wps[seg];
            Waypoint *b = &ctx->wps[seg+1];
            double dist = gc_distance(a->lat, a->lon, b->lat, b->lon);
            double seg_time = dist / speed_ms;   /* 秒 */
            int steps = (int)(seg_time / interval_s);
            if (steps < 1) steps = 1;
            double hdg = bearing(a->lat, a->lon, b->lat, b->lon);
            for (int s = 0; s <= steps; s++) {
                double f = (double)s / steps;
                double lat, lon;
                gc_interpolate(a->lat, a->lon, b->lat, b->lon, f, &lat, &lon);
                /* 高度剖面：固定翼用 climb_rate/descent_rate，VTOL 恒高 */
                double traveled = acc_dist + dist * f;
                double vrate = 0;
                double alt = compute_alt_profile(traveled, total_dist,
                                                  flight_alt, speed_ms, &vrate, &alt_params);
                if (emit_track_point(ctx, lat, lon, alt,
                                     speed_ms, hdg, vrate, &point_idx, &t0, interval_s,
                                     &last_lat, &last_lon, &last_alt))
                    goto done;
            }
            /* 阶段3：到达 hover_point_idx 航点后原地悬停(仅旋翼) */
            if ((seg + 1) == ctx->hover_point_idx && ctx->hover_duration > 0) {
                int hover_steps = (int)(ctx->hover_duration / interval_s);
                if (hover_steps < 1) hover_steps = 1;
                for (int h = 0; h < hover_steps; h++) {
                    if (emit_track_point(ctx, b->lat, b->lon, flight_alt,
                                         0.0, hdg, 0.0, &point_idx, &t0, interval_s,
                                         &last_lat, &last_lon, &last_alt))
                        goto done;
                }
            }
            acc_dist += dist;  /* 累计本段距离，供下段高度剖面计算 */
        }

        /* === 阶段4：VTOL 垂直降落(仅 vtol_capable，在 wps[n-1] 原地下降) === */
        if (ctx->vtol_capable && flight_alt > 0) {
            double vr = ctx->vert_climb_rate > 0 ? ctx->vert_climb_rate : 5.0;
            int landing_steps = (int)((flight_alt / vr) / interval_s);
            if (landing_steps < 1) landing_steps = 1;
            Waypoint *last = &ctx->wps[ctx->n_wp - 1];
            for (int s = 0; s <= landing_steps; s++) {
                double f = (double)s / landing_steps;
                double alt = flight_alt * (1.0 - f);
                if (emit_track_point(ctx, last->lat, last->lon, alt,
                                     0.0, 0.0, -vr, &point_idx, &t0, interval_s,
                                     &last_lat, &last_lon, &last_alt))
                    goto done;
            }
        }
    }

done:
    /* 仅自然结束(循环跑完)时标记 finished；
     * 若被外部 track_stop() 提前置 0，则保留调用方设置的状态(stopped/terminated)，
     * 避免覆盖。读取 g_running 判断是否为自然结束。 */
    pthread_mutex_lock(&g_mtx);
    int was_running = (plan_id < (int)(sizeof(g_running)/sizeof(g_running[0])))
                      ? g_running[plan_id] : 0;
    if (plan_id < (int)(sizeof(g_running)/sizeof(g_running[0])))
        g_running[plan_id] = 0;
    pthread_mutex_unlock(&g_mtx);
    if (was_running) {
        db_plan_update_status(plan_id, "finished");
    } else {
        /* 被 stop/terminate 强制终止 → 触发航迹中断告警(监控线程后续自动恢复) */
        alert_fire_interrupt(plan_id, ctx->callsign, last_lat, last_lon, last_alt);
    }

    /* 航迹结束：注销位置并清除单航迹类告警(中断类由监控线程自动恢复) */
    alerts_unregister(plan_id);

    free(ctx);
    return NULL;
}

int track_start(int flight_plan_id, char *err_msg, size_t err_msg_len)
{
    PlanDetail d = {0};
    if (db_plan_get_detail(flight_plan_id, &d) != 0) {
        if (err_msg) snprintf(err_msg, err_msg_len, "飞行计划不存在或缺少航线");
        return -1;
    }
    /* 禁飞区检查：航线任一航点落入当前生效的禁飞区则拒绝启动 */
    char nf_msg[256] = {0};
    int nf = db_airspace_check_prohibited(d.waypoints, nf_msg, sizeof(nf_msg));
    if (nf == 1) {
        fprintf(stderr, "[track] 计划 %d 禁飞区拦截: %s\n", flight_plan_id, nf_msg);
        if (err_msg) snprintf(err_msg, err_msg_len, "%s", nf_msg);
        return -3;
    }
    /* 防御：若该计划已有航迹线程在跑(g_running 已置位)，拒绝重复启动。
     * 与 plan_scheduler 的 db_plan_claim_scheduled CAS 形成双保险，
     * 避免手动启动与调度线程并发触发同一计划。 */
    pthread_mutex_lock(&g_mtx);
    if (flight_plan_id < (int)(sizeof(g_running)/sizeof(g_running[0])) &&
        g_running[flight_plan_id]) {
        pthread_mutex_unlock(&g_mtx);
        fprintf(stderr, "[track] 计划 %d 已在运行，拒绝重复启动\n", flight_plan_id);
        if (err_msg) snprintf(err_msg, err_msg_len, "该计划已在运行，请勿重复启动");
        return -2;
    }
    pthread_mutex_unlock(&g_mtx);
    TrackCtx *ctx = calloc(1, sizeof(TrackCtx));
    ctx->plan_id = flight_plan_id;
    snprintf(ctx->icao24, sizeof(ctx->icao24), "%s", d.icao24);
    snprintf(ctx->callsign, sizeof(ctx->callsign), "%s", d.callsign);
    ctx->flight_altitude = d.flight_altitude > 0 ? d.flight_altitude : 3000;
    ctx->flight_speed    = d.flight_speed    > 0 ? d.flight_speed    : 200;
    /* 性能参数(来自飞行器表) */
    ctx->climb_rate      = d.climb_rate;
    ctx->descent_rate    = d.descent_rate;
    ctx->vert_climb_rate = d.vert_climb_rate;
    ctx->vtol_capable    = d.vtol_capable;
    /* 悬停参数(-1=不悬停) */
    ctx->hover_point_idx = d.hover_point_idx;
    ctx->hover_duration  = d.hover_duration;
    ctx->n_wp = parse_waypoints(d.waypoints, ctx->wps, MAX_WAYPOINTS);
    if (ctx->n_wp == 0) {
        /* 无航线，用默认点（哈尔滨附近） */
        ctx->wps[0].lat = 45.75; ctx->wps[0].lon = 126.65; ctx->wps[0].alt = 3000;
        ctx->wps[1].lat = 46.00; ctx->wps[1].lon = 127.00; ctx->wps[1].alt = 3000;
        ctx->n_wp = 2;
    }
    /* 飞行方向：reverse 时反转航点数组，使航迹从航线末端飞向首端。
     * 反转在禁飞区检查(基于原始 wps_json)之后进行——同一组航点无论顺序
     * 都经过相同区域，故禁飞区检查与方向无关。后续逐段插值、航向计算、
     * 航迹偏离告警均基于反转后的 ctx->wps，自动正确。
     * hover_point_idx 不需翻转：前端提交的是反转后序号(与 direction 处理一致)。 */
    if (strcmp(d.direction, "reverse") == 0 && ctx->n_wp > 1) {
        for (int i = 0, j = ctx->n_wp - 1; i < j; i++, j--) {
            Waypoint tmp = ctx->wps[i];
            ctx->wps[i] = ctx->wps[j];
            ctx->wps[j] = tmp;
        }
    }

    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int r = pthread_create(&tid, &attr, track_thread, ctx);
    pthread_attr_destroy(&attr);
    return r == 0 ? 0 : -1;
}

void track_stop(int flight_plan_id)
{
    pthread_mutex_lock(&g_mtx);
    if (flight_plan_id < (int)(sizeof(g_running)/sizeof(g_running[0])))
        g_running[flight_plan_id] = 0;
    pthread_mutex_unlock(&g_mtx);
}

void track_stop_all(void)
{
    pthread_mutex_lock(&g_mtx);
    for (size_t i = 0; i < sizeof(g_running)/sizeof(g_running[0]); i++)
        g_running[i] = 0;
    pthread_mutex_unlock(&g_mtx);
}
