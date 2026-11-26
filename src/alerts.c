/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 sxzc (xzc@example.com)
 */

/* alerts.c —— 告警检测引擎
 *
 * 提供两类检测：
 *   1) 单航迹检测(偏离/超速/过高)：由航迹生成线程逐点调用 alert_check_track()
 *   2) 跨航迹检测(水平/垂直间隔) + 航迹中断检测：由后台监控线程周期执行
 *
 * 活跃告警状态在内存中维护(active/resolved)，同时持久化到 alerts 表，
 * 并通过 WebSocket 广播 on/off 事件(WS 不可用时前端轮询 /api/alerts/active)。
 * 告警恢复时自动标记 resolved，前端标牌自动停止闪烁。
 */

#define _GNU_SOURCE
#include "alerts.h"
#include "database.h"
#include "geo_shared.h"
#include "websocket_server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#define MAX_PLANS        2048
#define R_EARTH          6371000.0
#define MIN_HOLD_S       8.0     /* 告警最短保持时间，避免频繁抖动 */
#define MONITOR_INTERVAL 2.0     /* 监控线程周期(秒) */

/* 告警类型索引 */
enum {
    AT_ROUTE_DEVIATION = 0,
    AT_OVERSPEED,
    AT_OVER_ALTITUDE,
    AT_TRACK_INTERRUPT,
    AT_SEP_HORIZONTAL,
    AT_SEP_VERTICAL,
    AT_LOW_ALTITUDE,
    AT_AIRSPACE_PROHIBITED,   /* 禁飞区入侵(critical) */
    AT_AIRSPACE_RESTRICTED,   /* 限飞区入侵(warning) */
    AT_TYPE_COUNT
};

static const char *ALERT_TYPE_NAME[AT_TYPE_COUNT] = {
    "route_deviation", "overspeed", "over_altitude",
    "track_interrupt", "sep_horizontal", "sep_vertical", "low_altitude",
    "airspace_prohibited", "airspace_restricted"
};

typedef struct {
    int    active;
    double trigger_ts;   /* 触发时间(秒) */
    char   severity[16]; /* 告警级别(critical/warning)，供 WS 快照使用 */
    char   message[256]; /* 告警描述，供 WS 快照使用 */
    double lat;          /* 触发位置，供 WS 快照使用 */
    double lon;
    double alt;
} AlertState;

static TrackPosition g_pos[MAX_PLANS];
static AlertState    g_alert[MAX_PLANS][AT_TYPE_COUNT];
static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_monitor_tid = 0;
static int g_monitor_running = 0;

/* 点到航线段(大圆)的近似垂直距离(米)：取交叉距离与到两端点距离的最小值
 * gc_distance/bearing/geo_deg2rad 来自 geo_shared.h，R_EARTH 在本文件 L26 定义 */
static double point_to_route_distance(double lat, double lon,
                                      const Waypoint *wps, int n_wp)
{
    if (!wps || n_wp < 1) return 0.0;
    double best = 1e18;
    for (int i = 0; i < n_wp; i++) {
        double d = gc_distance(lat, lon, wps[i].lat, wps[i].lon);
        if (d < best) best = d;
    }
    /* 逐段交叉距离 */
    for (int i = 0; i < n_wp - 1; i++) {
        double d13 = gc_distance(wps[i].lat, wps[i].lon, lat, lon);
        double t13 = bearing(wps[i].lat, wps[i].lon, lat, lon);
        double t12 = bearing(wps[i].lat, wps[i].lon, wps[i+1].lat, wps[i+1].lon);
        double dxt = fabs(asin(sin(d13 / R_EARTH) * sin(geo_deg2rad(t13 - t12)))) * R_EARTH;
        if (dxt < best) best = dxt;
    }
    return best;
}

/* ---------- 告警状态管理 ---------- */

static void broadcast_alert(const char *action, int plan_id, const char *type,
                            const char *severity, const char *msg,
                            double lat, double lon, double alt)
{
    char json[768];
    snprintf(json, sizeof(json),
             "{\"type\":\"alert\",\"action\":\"%s\",\"alert_type\":\"%s\","
             "\"severity\":\"%s\",\"flight_plan_id\":%d,\"message\":\"%s\","
             "\"lat\":%.6f,\"lon\":%.6f,\"alt\":%.2f}",
             action, type, severity ? severity : "warning",
             plan_id, msg ? msg : "", lat, lon, alt);
    websocket_broadcast(json);
}

/* 触发告警：未活跃时入库 + 广播 ON */
static void alert_set(int plan_id, int type_idx, const char *severity,
                      const char *msg, double lat, double lon, double alt)
{
    pthread_mutex_lock(&g_mtx);
    int was_active = g_alert[plan_id][type_idx].active;
    g_alert[plan_id][type_idx].active = 1;
    g_alert[plan_id][type_idx].trigger_ts = (double)time(NULL);
    /* 保存告警详情，供 WS 新连接时生成活跃告警快照 */
    snprintf(g_alert[plan_id][type_idx].severity, sizeof(g_alert[plan_id][type_idx].severity),
             "%s", severity ? severity : "warning");
    snprintf(g_alert[plan_id][type_idx].message, sizeof(g_alert[plan_id][type_idx].message),
             "%s", msg ? msg : "");
    g_alert[plan_id][type_idx].lat = lat;
    g_alert[plan_id][type_idx].lon = lon;
    g_alert[plan_id][type_idx].alt = alt;
    pthread_mutex_unlock(&g_mtx);
    if (was_active) return;  /* 已活跃，不重复入库 */
    db_alert_create(plan_id, ALERT_TYPE_NAME[type_idx], severity, msg, lat, lon, alt, NULL);
    broadcast_alert("on", plan_id, ALERT_TYPE_NAME[type_idx], severity, msg, lat, lon, alt);
    printf("[alert] ON  plan=%d type=%s : %s\n", plan_id, ALERT_TYPE_NAME[type_idx], msg);
}

/* 清除告警：活跃且超过最短保持时间时入库恢复 + 广播 OFF */
static void alert_clear(int plan_id, int type_idx)
{
    pthread_mutex_lock(&g_mtx);
    int active = g_alert[plan_id][type_idx].active;
    double trig = g_alert[plan_id][type_idx].trigger_ts;
    if (active && ((double)time(NULL) - trig) < MIN_HOLD_S) {
        pthread_mutex_unlock(&g_mtx);
        return;  /* 未过最短保持时间，暂不恢复 */
    }
    g_alert[plan_id][type_idx].active = 0;
    pthread_mutex_unlock(&g_mtx);
    if (!active) return;
    db_alert_resolve(plan_id, ALERT_TYPE_NAME[type_idx]);
    broadcast_alert("off", plan_id, ALERT_TYPE_NAME[type_idx], NULL, "", 0, 0, 0);
    printf("[alert] OFF plan=%d type=%s\n", plan_id, ALERT_TYPE_NAME[type_idx]);
}

/* 强制清除告警(跳过最短保持时间检查)：用于航迹结束清理，
 * 避免 unregister 后无检测循环再触碰导致告警永久滞留。 */
static void alert_clear_force(int plan_id, int type_idx)
{
    pthread_mutex_lock(&g_mtx);
    int active = g_alert[plan_id][type_idx].active;
    g_alert[plan_id][type_idx].active = 0;
    pthread_mutex_unlock(&g_mtx);
    if (!active) return;
    db_alert_resolve(plan_id, ALERT_TYPE_NAME[type_idx]);
    broadcast_alert("off", plan_id, ALERT_TYPE_NAME[type_idx], NULL, "", 0, 0, 0);
    printf("[alert] OFF(force) plan=%d type=%s\n", plan_id, ALERT_TYPE_NAME[type_idx]);
}

/* 生成当前所有活跃告警的 JSON 快照(供 WS 新连接初始化推送)。
 * 格式：{"type":"alert_snapshot","data":[{flight_plan_id,alert_type,severity,message,lat,lon,alt},...]}
 * 从内存状态(g_alert)生成，不查 DB，避免阻塞 lws 服务线程。
 * 调用方负责 free 返回值。线程安全(加 g_mtx)。 */
char *alert_active_snapshot(void)
{
    size_t cap = 8192;
    char *out = malloc(cap);
    if (!out) return NULL;
    size_t off = 0;
    off += snprintf(out + off, cap - off, "{\"type\":\"alert_snapshot\",\"data\":[");

    pthread_mutex_lock(&g_mtx);
    int first = 1;
    for (int p = 0; p < MAX_PLANS; p++) {
        for (int t = 0; t < AT_TYPE_COUNT; t++) {
            if (!g_alert[p][t].active) continue;
            AlertState *a = &g_alert[p][t];
            char buf[512];
            int m = snprintf(buf, sizeof(buf),
                "%s{\"flight_plan_id\":%d,\"alert_type\":\"%s\",\"severity\":\"%s\","
                "\"message\":\"%s\",\"lat\":%.6f,\"lon\":%.6f,\"alt\":%.2f}",
                first ? "" : ",", p, ALERT_TYPE_NAME[t],
                a->severity[0] ? a->severity : "warning",
                a->message, a->lat, a->lon, a->alt);
            while (off + (size_t)m + 8 > cap) { cap *= 2; out = realloc(out, cap); }
            memcpy(out + off, buf, (size_t)m); off += (size_t)m;
            first = 0;
        }
    }
    pthread_mutex_unlock(&g_mtx);

    off += snprintf(out + off, cap - off, "]}");
    return out;
}

/* 查询某计划当前是否有任意活跃告警(供前端标牌闪烁判断) */
static int plan_has_active_alert(int plan_id)
{
    for (int t = 0; t < AT_TYPE_COUNT; t++)
        if (g_alert[plan_id][t].active) return 1;
    return 0;
}

/* ---------- 位置注册表 ---------- */

void alerts_update_position(int plan_id, const char *callsign, const char *icao24,
                            double lat, double lon, double alt, double vel, double ts,
                            int flight_altitude, int flight_speed,
                            const Waypoint *wps, int n_wp)
{
    if (plan_id <= 0 || plan_id >= MAX_PLANS) return;
    pthread_mutex_lock(&g_mtx);
    TrackPosition *p = &g_pos[plan_id];
    p->valid = 1;
    p->plan_id = plan_id;
    if (callsign) snprintf(p->callsign, sizeof(p->callsign), "%s", callsign);
    if (icao24)   snprintf(p->icao24, sizeof(p->icao24), "%s", icao24);
    p->lat = lat; p->lon = lon; p->alt = alt; p->vel = vel; p->ts = ts;
    p->flight_altitude = flight_altitude;
    p->flight_speed = flight_speed;
    p->wps = wps; p->n_wp = n_wp;
    pthread_mutex_unlock(&g_mtx);
}

void alerts_unregister(int plan_id)
{
    if (plan_id <= 0 || plan_id >= MAX_PLANS) return;
    pthread_mutex_lock(&g_mtx);
    /* 清空位置 */
    memset(&g_pos[plan_id], 0, sizeof(TrackPosition));
    pthread_mutex_unlock(&g_mtx);
    /* 航迹结束：强制清除该计划所有单航迹类 + 间隔类告警
     * (中断类由 alert_fire_interrupt 显式触发，监控线程后续自动恢复)。
     * 使用 force 版本跳过 MIN_HOLD_S，避免 unregister 后无检测循环触碰导致告警永久滞留。 */
    alert_clear_force(plan_id, AT_ROUTE_DEVIATION);
    alert_clear_force(plan_id, AT_OVERSPEED);
    alert_clear_force(plan_id, AT_OVER_ALTITUDE);
    alert_clear_force(plan_id, AT_LOW_ALTITUDE);
    alert_clear_force(plan_id, AT_SEP_HORIZONTAL);
    alert_clear_force(plan_id, AT_SEP_VERTICAL);
    alert_clear_force(plan_id, AT_AIRSPACE_PROHIBITED);
    alert_clear_force(plan_id, AT_AIRSPACE_RESTRICTED);
}

void alert_fire_interrupt(int plan_id, const char *callsign,
                          double lat, double lon, double alt)
{
    char msg[256];
    snprintf(msg, sizeof(msg), "航迹中断告警: %s 航迹已停止",
             callsign ? callsign : "");
    alert_set(plan_id, AT_TRACK_INTERRUPT, "critical", msg, lat, lon, alt);
}

/* ---------- 实时空域入侵检测(mqtt recv 路径，无 plan_id) ---------- */

#define MAX_RT_TRACKS 256
typedef struct {
    char   icao24[16];
    char   callsign[32];
    int    prohib_alert_id;   /* 活跃的禁飞区告警 ID，0=无 */
    int    restr_alert_id;    /* 活跃的限飞区告警 ID，0=无 */
} RtAirspaceState;
static RtAirspaceState g_rt_airspace[MAX_RT_TRACKS];
static int g_rt_airspace_n = 0;
static pthread_mutex_t g_rt_mtx = PTHREAD_MUTEX_INITIALIZER;

/* 查找或创建 icao24 对应的实时状态条目，返回索引，-1=满 */
static int rt_airspace_find(const char *icao24)
{
    for (int i = 0; i < g_rt_airspace_n; i++)
        if (strcmp(g_rt_airspace[i].icao24, icao24) == 0) return i;
    if (g_rt_airspace_n >= MAX_RT_TRACKS) return -1;
    int i = g_rt_airspace_n++;
    snprintf(g_rt_airspace[i].icao24, sizeof(g_rt_airspace[i].icao24), "%s", icao24);
    g_rt_airspace[i].callsign[0] = '\0';
    g_rt_airspace[i].prohib_alert_id = 0;
    g_rt_airspace[i].restr_alert_id = 0;
    return i;
}

void alert_check_airspace_realtime(const char *icao24, const char *callsign,
                                   double lat, double lon, double alt)
{
    if (!icao24 || !icao24[0]) return;

    int as_id = 0;
    char as_name[128] = {0};
    int viol = db_airspace_check_violation(lat, lon, &as_id, as_name, sizeof(as_name));

    pthread_mutex_lock(&g_rt_mtx);
    int idx = rt_airspace_find(icao24);
    if (idx < 0) { pthread_mutex_unlock(&g_rt_mtx); return; }
    if (callsign && callsign[0])
        snprintf(g_rt_airspace[idx].callsign, sizeof(g_rt_airspace[idx].callsign), "%s", callsign);
    int prohib_id = g_rt_airspace[idx].prohib_alert_id;
    int restr_id  = g_rt_airspace[idx].restr_alert_id;
    pthread_mutex_unlock(&g_rt_mtx);

    const char *cs = g_rt_airspace[idx].callsign[0] ? g_rt_airspace[idx].callsign : icao24;

    /* 禁飞区处理：进入→创建，离开→恢复 */
    if (viol == 1) {
        if (prohib_id == 0) {
            char msg[256];
            snprintf(msg, sizeof(msg), "禁飞区入侵告警: %s 进入禁飞区[%s](ID:%d)", cs, as_name, as_id);
            int new_id = 0;
            db_alert_create(0, "airspace_prohibited", "critical", msg, lat, lon, alt, &new_id);
            pthread_mutex_lock(&g_rt_mtx);
            g_rt_airspace[idx].prohib_alert_id = new_id;
            pthread_mutex_unlock(&g_rt_mtx);
            printf("[alert] RT-ON  %s airspace_prohibited: %s\n", icao24, msg);
        }
        /* 若有限飞区告警活跃，禁飞区优先→恢复限飞区 */
        if (restr_id != 0) {
            db_alert_resolve_by_id(restr_id);
            pthread_mutex_lock(&g_rt_mtx);
            g_rt_airspace[idx].restr_alert_id = 0;
            pthread_mutex_unlock(&g_rt_mtx);
        }
    } else {
        if (prohib_id != 0) {
            db_alert_resolve_by_id(prohib_id);
            pthread_mutex_lock(&g_rt_mtx);
            g_rt_airspace[idx].prohib_alert_id = 0;
            pthread_mutex_unlock(&g_rt_mtx);
            printf("[alert] RT-OFF %s airspace_prohibited\n", icao24);
        }
    }

    /* 限飞区处理（仅在未命中禁飞区时） */
    if (viol == 2) {
        if (restr_id == 0) {
            char msg[256];
            snprintf(msg, sizeof(msg), "限飞区入侵告警: %s 进入限飞区[%s](ID:%d)", cs, as_name, as_id);
            int new_id = 0;
            db_alert_create(0, "airspace_restricted", "warning", msg, lat, lon, alt, &new_id);
            pthread_mutex_lock(&g_rt_mtx);
            g_rt_airspace[idx].restr_alert_id = new_id;
            pthread_mutex_unlock(&g_rt_mtx);
            printf("[alert] RT-ON  %s airspace_restricted: %s\n", icao24, msg);
        }
    } else if (viol != 1) {  /* 既不在禁飞区也不在限飞区 */
        if (restr_id != 0) {
            db_alert_resolve_by_id(restr_id);
            pthread_mutex_lock(&g_rt_mtx);
            g_rt_airspace[idx].restr_alert_id = 0;
            pthread_mutex_unlock(&g_rt_mtx);
            printf("[alert] RT-OFF %s airspace_restricted\n", icao24);
        }
    }
}

/* ---------- 单航迹检测 ---------- */

int alert_check_track(int plan_id, double lat, double lon, double alt, double vel,
                      double vrate,
                      int flight_altitude, int flight_speed,
                      const Waypoint *wps, int n_wp)
{
    /* 1) 航迹偏离航线 > 30km */
    double dev = point_to_route_distance(lat, lon, wps, n_wp);
    if (dev > ALERT_DEVIATION_M) {
        char msg[256];
        snprintf(msg, sizeof(msg), "航迹偏离告警: 偏离航线 %.1fkm", dev / 1000.0);
        alert_set(plan_id, AT_ROUTE_DEVIATION, "warning", msg, lat, lon, alt);
    } else {
        alert_clear(plan_id, AT_ROUTE_DEVIATION);
    }

    /* 2) 航速高于计划设定 5% */
    if (flight_speed > 0 && vel > flight_speed * ALERT_OVERSPEED_RATIO) {
        char msg[256];
        snprintf(msg, sizeof(msg), "超速告警: 当前 %.0fm/s 超过计划 %dm/s 的5%%",
                 vel, flight_speed);
        alert_set(plan_id, AT_OVERSPEED, "warning", msg, lat, lon, alt);
    } else {
        alert_clear(plan_id, AT_OVERSPEED);
    }

    /* 3) 飞行高度高于计划设定 5% (低于地形海拔500m 条件预留) */
    if (flight_altitude > 0 && alt > flight_altitude * ALERT_OVERALT_RATIO) {
        char msg[256];
        snprintf(msg, sizeof(msg), "高度超限告警: 当前 %.0fm 超过计划 %dm 的5%%",
                 alt, flight_altitude);
        alert_set(plan_id, AT_OVER_ALTITUDE, "warning", msg, lat, lon, alt);
    } else {
        alert_clear(plan_id, AT_OVER_ALTITUDE);
    }

    /* 低空告警(高度<150m)：爬升/下降阶段(|vrate|>0.5)的低空是起飞/降落正常现象，跳过；
     * 仅巡航阶段触发，避免动态高度剖面导致每次起降都误报。 */
    if (alt < 150.0 && fabs(vrate) < 0.5) {
        char msg[256];
        snprintf(msg, sizeof(msg), "低空告警: 高度 %.0fm", alt);
        alert_set(plan_id, AT_LOW_ALTITUDE, "warning", msg, lat, lon, alt);
    } else {
        alert_clear(plan_id, AT_LOW_ALTITUDE);
    }

    /* 空域入侵检测：禁飞区→critical, 限飞区→warning */
    {
        int as_id = 0;
        char as_name[128] = {0};
        int viol = db_airspace_check_violation(lat, lon, &as_id, as_name, sizeof(as_name));
        if (viol == 1) {
            char msg[256];
            snprintf(msg, sizeof(msg), "禁飞区入侵告警: 航迹进入禁飞区[%s](ID:%d)", as_name, as_id);
            alert_set(plan_id, AT_AIRSPACE_PROHIBITED, "critical", msg, lat, lon, alt);
            alert_clear(plan_id, AT_AIRSPACE_RESTRICTED);  /* 禁飞区优先，清除限飞区告警 */
        } else if (viol == 2) {
            char msg[256];
            snprintf(msg, sizeof(msg), "限飞区入侵告警: 航迹进入限飞区[%s](ID:%d)", as_name, as_id);
            alert_set(plan_id, AT_AIRSPACE_RESTRICTED, "warning", msg, lat, lon, alt);
            alert_clear(plan_id, AT_AIRSPACE_PROHIBITED);
        } else {
            alert_clear(plan_id, AT_AIRSPACE_PROHIBITED);
            alert_clear(plan_id, AT_AIRSPACE_RESTRICTED);
        }
    }

    /* 航迹在产生新点 → 中断告警应解除 */
    alert_clear(plan_id, AT_TRACK_INTERRUPT);

    return plan_has_active_alert(plan_id);
}

/* ---------- 监控线程：间隔检测 + 中断检测 ---------- */

static void check_separation(void)
{
    int n = 0;
    int idx[MAX_PLANS];
    static TrackPosition snap[MAX_PLANS];  /* 静态分配避免栈溢出；监控线程单实例，无需可重入 */
    pthread_mutex_lock(&g_mtx);
    for (int i = 1; i < MAX_PLANS; i++)
        if (g_pos[i].valid) idx[n++] = i;
    /* 快照位置避免长时间持锁 */
    for (int k = 0; k < n; k++) snap[k] = g_pos[idx[k]];
    pthread_mutex_unlock(&g_mtx);

    /* 标记各计划是否违反间隔 */
    char hviol[MAX_PLANS] = {0}, vviol[MAX_PLANS] = {0};
    for (int a = 0; a < n; a++) {
        for (int b = a + 1; b < n; b++) {
            double dh = gc_distance(snap[a].lat, snap[a].lon, snap[b].lat, snap[b].lon);
            if (dh < ALERT_SEP_HORIZONTAL_M) {
                hviol[idx[a]] = 1; hviol[idx[b]] = 1;
                if (fabs(snap[a].alt - snap[b].alt) < ALERT_SEP_VERTICAL_M) {
                    vviol[idx[a]] = 1; vviol[idx[b]] = 1;
                }
            }
        }
    }
    for (int k = 0; k < n; k++) {
        int pid = idx[k];
        if (hviol[pid]) {
            char msg[256];
            snprintf(msg, sizeof(msg), "水平间隔告警: %s 与其他飞行器水平间隔小于10km",
                     snap[k].callsign[0] ? snap[k].callsign : snap[k].icao24);
            alert_set(pid, AT_SEP_HORIZONTAL, "critical", msg, snap[k].lat, snap[k].lon, snap[k].alt);
        } else {
            alert_clear(pid, AT_SEP_HORIZONTAL);
        }
        if (vviol[pid]) {
            char msg[256];
            snprintf(msg, sizeof(msg), "垂直间隔告警: %s 与其他飞行器垂直间隔小于300m",
                     snap[k].callsign[0] ? snap[k].callsign : snap[k].icao24);
            alert_set(pid, AT_SEP_VERTICAL, "critical", msg, snap[k].lat, snap[k].lon, snap[k].alt);
        } else {
            alert_clear(pid, AT_SEP_VERTICAL);
        }
    }
}

static void check_interruption(void)
{
    double now = (double)time(NULL);
    for (int i = 1; i < MAX_PLANS; i++) {
        pthread_mutex_lock(&g_mtx);
        int valid = g_pos[i].valid;
        double ts = g_pos[i].ts;
        int int_active = g_alert[i][AT_TRACK_INTERRUPT].active;
        TrackPosition p = g_pos[i];
        pthread_mutex_unlock(&g_mtx);

        if (valid && (now - ts) > ALERT_INTERRUPT_S) {
            /* 位置仍在注册但超时无更新 → 中断 */
            char msg[256];
            snprintf(msg, sizeof(msg), "航迹中断告警: %s 超过%.0f秒无更新",
                     p.callsign[0] ? p.callsign : p.icao24, ALERT_INTERRUPT_S);
            alert_set(i, AT_TRACK_INTERRUPT, "critical", msg, p.lat, p.lon, p.alt);
        } else if (!valid && int_active) {
            /* 航迹已结束且中断告警仍活跃 → 自动恢复 */
            alert_clear(i, AT_TRACK_INTERRUPT);
        }
    }
}

static void *monitor_thread(void *arg)
{
    (void)arg;
    while (g_monitor_running) {
        check_separation();
        check_interruption();
        usleep((useconds_t)(MONITOR_INTERVAL * 1000000));
    }
    return NULL;
}

int alerts_monitor_start(void)
{
    if (g_monitor_running) return 0;
    g_monitor_running = 1;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_JOINABLE);
    int r = pthread_create(&g_monitor_tid, &attr, monitor_thread, NULL);
    pthread_attr_destroy(&attr);
    if (r != 0) { g_monitor_running = 0; return -1; }
    printf("[alert] 监控线程已启动 (间隔<%.0fm 垂直<%.0fm 中断>%.0fs)\n",
           ALERT_SEP_HORIZONTAL_M, ALERT_SEP_VERTICAL_M, ALERT_INTERRUPT_S);
    return 0;
}

void alerts_monitor_stop(void)
{
    g_monitor_running = 0;
    if (g_monitor_tid) {
        pthread_join(g_monitor_tid, NULL);
        g_monitor_tid = 0;
    }
}
