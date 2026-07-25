/* track_generator.c —— 根据飞行计划+航线+飞行器生成航迹并发布 */

#define _GNU_SOURCE
#include "track_generator.h"
#include "adsb_codec.h"
#include "database.h"
#include "config.h"
#include "mqtt_client.h"
#include "websocket_server.h"
#include "alerts.h"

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

/* 地球半径（米），用于大圆距离与插值 */
#define R_EARTH 6371000.0

static double deg2rad(double d) { return d * M_PI / 180.0; }
static double rad2deg(double r) { return r * 180.0 / M_PI; }

/* 两点间大圆距离（米） */
static double gc_distance(double lat1, double lon1, double lat2, double lon2)
{
    double dlat = deg2rad(lat2 - lat1);
    double dlon = deg2rad(lon2 - lon1);
    double a = sin(dlat/2) * sin(dlat/2) +
               cos(deg2rad(lat1)) * cos(deg2rad(lat2)) * sin(dlon/2) * sin(dlon/2);
    double c = 2 * atan2(sqrt(a), sqrt(1-a));
    return R_EARTH * c;
}

/* 沿大圆按比例 f(0~1) 插值 */
static void gc_interpolate(double lat1, double lon1, double lat2, double lon2,
                           double f, double *out_lat, double *out_lon)
{
    double phi1 = deg2rad(lat1), lam1 = deg2rad(lon1);
    double phi2 = deg2rad(lat2), lam2 = deg2rad(lon2);
    double d = 2 * asin(sqrt(pow(sin((phi2-phi1)/2),2) +
                             cos(phi1)*cos(phi2)*pow(sin((lam2-lam1)/2),2)));
    if (d < 1e-9) { *out_lat = lat1; *out_lon = lon1; return; }
    double A = sin((1-f)*d) / sin(d);
    double B = sin(f*d) / sin(d);
    double x = A*cos(phi1)*cos(lam1) + B*cos(phi2)*cos(lam2);
    double y = A*cos(phi1)*sin(lam1) + B*cos(phi2)*sin(lam2);
    double z = A*sin(phi1) + B*sin(phi2);
    double phi = atan2(z, sqrt(x*x + y*y));
    double lam = atan2(y, x);
    *out_lat = rad2deg(phi);
    *out_lon = rad2deg(lam);
}

/* 解析 waypoints JSON 数组 [{lat,lon,alt},...] */
static int parse_waypoints(const char *json, Waypoint *wps, int max)
{
    cJSON *arr = cJSON_Parse(json);
    if (!arr || !cJSON_IsArray(arr)) { if (arr) cJSON_Delete(arr); return 0; }
    int n = cJSON_GetArraySize(arr);
    if (n > max) n = max;
    int cnt = 0;
    for (int i = 0; i < n; i++) {
        cJSON *it = cJSON_GetArrayItem(arr, i);
        cJSON *jlat = cJSON_GetObjectItem(it, "lat");
        cJSON *jlon = cJSON_GetObjectItem(it, "lon");
        cJSON *jalt = cJSON_GetObjectItem(it, "alt");
        if (!jlat || !jlon) continue;
        wps[cnt].lat = jlat->valuedouble;
        wps[cnt].lon = jlon->valuedouble;
        wps[cnt].alt = jalt ? jalt->valuedouble : 3000.0;
        cnt++;
    }
    cJSON_Delete(arr);
    return cnt;
}

/* 航向角（度）：从 p1 -> p2 */
static double bearing(double lat1, double lon1, double lat2, double lon2)
{
    double phi1 = deg2rad(lat1), phi2 = deg2rad(lat2);
    double dl = deg2rad(lon2 - lon1);
    double y = sin(dl) * cos(phi2);
    double x = cos(phi1)*sin(phi2) - sin(phi1)*cos(phi2)*cos(dl);
    double b = atan2(y, x);
    return rad2deg(fmod(b + 2*M_PI, 2*M_PI));
}

typedef struct {
    int plan_id;
    Waypoint wps[MAX_WAYPOINTS];
    int n_wp;
    char icao24[16];
    char callsign[32];
    int  flight_altitude; /* 飞行计划指定高度(米) */
    int  flight_speed;    /* 飞行计划指定速度(m/s) */
} TrackCtx;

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

    if (ctx->n_wp < 2) {
        /* 单点：原地生成一个点 */
        AdsbMessage m = {0};
        m.flight_plan_id = plan_id;
        snprintf(m.icao24, sizeof(m.icao24), "%s", ctx->icao24);
        snprintf(m.callsign, sizeof(m.callsign), "%s", ctx->callsign);
        m.lat = ctx->wps[0].lat;
        m.lon = ctx->wps[0].lon;
        m.alt = flight_alt;
        m.vel = speed_ms;
        m.heading = 0;
        m.vrate = 0;
        m.ts = (double)time(NULL);
        char *hex = cat21_to_hex(&m);
        db_adsb_insert(plan_id, m.icao24, m.callsign, m.lat, m.lon, m.alt,
                       m.vel, m.heading, m.vrate, m.ts, hex, "send");
        mqtt_publish(hex);
        websocket_broadcast(hex);
        free(hex);
        /* 注册位置 + 单航迹告警检测 */
        alerts_update_position(plan_id, ctx->callsign, ctx->icao24, m.lat, m.lon,
                               m.alt, m.vel, m.ts, ctx->flight_altitude, ctx->flight_speed,
                               ctx->wps, ctx->n_wp);
        alert_check_track(plan_id, m.lat, m.lon, m.alt, m.vel,
                          ctx->flight_altitude, ctx->flight_speed, ctx->wps, ctx->n_wp);
        last_lat = m.lat; last_lon = m.lon; last_alt = m.alt;
    } else {
        /* 逐段插值 */
        for (int seg = 0; seg < ctx->n_wp - 1; seg++) {
            Waypoint *a = &ctx->wps[seg];
            Waypoint *b = &ctx->wps[seg+1];
            double dist = gc_distance(a->lat, a->lon, b->lat, b->lon);
            double seg_time = dist / speed_ms;   /* 秒 */
            int steps = (int)(seg_time / interval_s);
            if (steps < 1) steps = 1;
            double hdg = bearing(a->lat, a->lon, b->lat, b->lon);
            for (int s = 0; s <= steps; s++) {
                /* 检查是否被取消 */
                pthread_mutex_lock(&g_mtx);
                int run = (plan_id < (int)(sizeof(g_running)/sizeof(g_running[0]))) ?
                          g_running[plan_id] : 1;
                pthread_mutex_unlock(&g_mtx);
                if (!run) goto done;

                double f = (double)s / steps;
                double lat, lon;
                gc_interpolate(a->lat, a->lon, b->lat, b->lon, f, &lat, &lon);
                /* 使用飞行计划指定高度，而非航点默认高度 */
                double alt = flight_alt;

                AdsbMessage m = {0};
                m.flight_plan_id = plan_id;
                snprintf(m.icao24, sizeof(m.icao24), "%s", ctx->icao24);
                snprintf(m.callsign, sizeof(m.callsign), "%s", ctx->callsign);
                m.lat = lat;
                m.lon = lon;
                m.alt = alt;
                m.vel = speed_ms;
                m.heading = hdg;
                m.vrate = 0;
                m.ts = (double)time(NULL);

                /* CAT21 v2.6 二进制报文: 编码为 hex, 存入 DB 原始报文字段,
                 * 通过 MQTT 和 WebSocket 广播原始 hex, 不再生成 JSON */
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
                                  ctx->flight_altitude, ctx->flight_speed, ctx->wps, ctx->n_wp);
                last_lat = m.lat; last_lon = m.lon; last_alt = m.alt;

                usleep((useconds_t)(interval_s * 1000000));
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
    char icao24[16] = {0}, callsign[32] = {0}, wps_json[8192] = {0};
    char direction[16] = {0};
    int max_speed = 0, max_alt = 0;
    int flight_altitude = 0, flight_speed = 0;
    if (db_plan_get_detail(flight_plan_id, icao24, sizeof(icao24),
                           callsign, sizeof(callsign),
                           &max_speed, &max_alt,
                           &flight_altitude, &flight_speed,
                           wps_json, sizeof(wps_json),
                           direction, sizeof(direction)) != 0) {
        if (err_msg) snprintf(err_msg, err_msg_len, "飞行计划不存在或缺少航线");
        return -1;
    }
    /* 禁飞区检查：航线任一航点落入当前生效的禁飞区则拒绝启动 */
    char nf_msg[256] = {0};
    int nf = db_airspace_check_prohibited(wps_json, nf_msg, sizeof(nf_msg));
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
    snprintf(ctx->icao24, sizeof(ctx->icao24), "%s", icao24);
    snprintf(ctx->callsign, sizeof(ctx->callsign), "%s", callsign);
    ctx->flight_altitude = flight_altitude > 0 ? flight_altitude : 3000;
    ctx->flight_speed    = flight_speed > 0 ? flight_speed : 200;
    ctx->n_wp = parse_waypoints(wps_json, ctx->wps, MAX_WAYPOINTS);
    if (ctx->n_wp == 0) {
        /* 无航线，用默认点（哈尔滨附近） */
        ctx->wps[0].lat = 45.75; ctx->wps[0].lon = 126.65; ctx->wps[0].alt = 3000;
        ctx->wps[1].lat = 46.00; ctx->wps[1].lon = 127.00; ctx->wps[1].alt = 3000;
        ctx->n_wp = 2;
    }
    /* 飞行方向：reverse 时反转航点数组，使航迹从航线末端飞向首端。
     * 反转在禁飞区检查(基于原始 wps_json)之后进行——同一组航点无论顺序
     * 都经过相同区域，故禁飞区检查与方向无关。后续逐段插值、航向计算、
     * 航迹偏离告警均基于反转后的 ctx->wps，自动正确。 */
    if (strcmp(direction, "reverse") == 0 && ctx->n_wp > 1) {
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
