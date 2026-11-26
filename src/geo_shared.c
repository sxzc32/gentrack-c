/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 sxzc (xzc@example.com)
 */

/* geo_shared.c —— 共享大圆几何工具实现
 *
 * 提取自 track_generator.c（gc_distance/gc_interpolate/bearing/parse_waypoints）
 * 与 alerts.c，消除重复定义；新增 route_length/project_along_route（移植自
 * 前端 geo.js:53-92），供仿真引擎 sim_engine.c 使用。
 */

#define _GNU_SOURCE
#include "geo_shared.h"

#include <cJSON.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

double geo_deg2rad(double d) { return d * M_PI / 180.0; }
double geo_rad2deg(double r) { return r * 180.0 / M_PI; }

/* 两点间大圆距离(米) —— haversine */
double gc_distance(double lat1, double lon1, double lat2, double lon2)
{
    double dlat = geo_deg2rad(lat2 - lat1);
    double dlon = geo_deg2rad(lon2 - lon1);
    double a = sin(dlat/2) * sin(dlat/2) +
               cos(geo_deg2rad(lat1)) * cos(geo_deg2rad(lat2)) * sin(dlon/2) * sin(dlon/2);
    double c = 2 * atan2(sqrt(a), sqrt(1-a));
    return GEO_R_EARTH * c;
}

/* 沿大圆按比例 f(0~1) 插值 */
void gc_interpolate(double lat1, double lon1, double lat2, double lon2,
                    double f, double *out_lat, double *out_lon)
{
    double phi1 = geo_deg2rad(lat1), lam1 = geo_deg2rad(lon1);
    double phi2 = geo_deg2rad(lat2), lam2 = geo_deg2rad(lon2);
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
    *out_lat = geo_rad2deg(phi);
    *out_lon = geo_rad2deg(lam);
}

/* 解析 waypoints JSON 数组 [{lat,lon,alt},...] */
int parse_waypoints(const char *json, Waypoint *wps, int max)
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

/* 航向角(度)：从 p1 -> p2 */
double bearing(double lat1, double lon1, double lat2, double lon2)
{
    double phi1 = geo_deg2rad(lat1), phi2 = geo_deg2rad(lat2);
    double dl = geo_deg2rad(lon2 - lon1);
    double y = sin(dl) * cos(phi2);
    double x = cos(phi1)*sin(phi2) - sin(phi1)*cos(phi2)*cos(dl);
    double b = atan2(y, x);
    return geo_rad2deg(fmod(b + 2*M_PI, 2*M_PI));
}

/* 从起点按指定航向飞行 distance 米的终点坐标(大圆公式) */
void destination_point(double lat, double lon, double bearing_deg,
                       double distance_m, double *out_lat, double *out_lon)
{
    double phi1 = geo_deg2rad(lat);
    double lam1 = geo_deg2rad(lon);
    double theta = geo_deg2rad(bearing_deg);
    double delta = distance_m / GEO_R_EARTH;   /* 角距离 */
    double phi2 = asin(sin(phi1) * cos(delta) + cos(phi1) * sin(delta) * cos(theta));
    double lam2 = lam1 + atan2(sin(theta) * sin(delta) * cos(phi1),
                               cos(delta) - sin(phi1) * sin(phi2));
    *out_lat = geo_rad2deg(phi2);
    *out_lon = geo_rad2deg(lam2);
}

/* === 仿真专用（移植自前端 geo.js:53-92） === */

/* 累加大圆距离(米) */
double route_length(const Waypoint *wps, int n)
{
    if (!wps || n < 2) return 0.0;
    double total = 0.0;
    for (int i = 0; i < n - 1; i++)
        total += gc_distance(wps[i].lat, wps[i].lon, wps[i+1].lat, wps[i+1].lon);
    return total;
}

/* 沿航线行进 distance 米的位置，超出总长返回末点 */
int project_along_route(const Waypoint *wps, int n, double distance, RouteProj *out)
{
    if (!wps || n == 0 || !out) return 0;
    if (n == 1 || distance <= 0) {
        out->lat = wps[0].lat;
        out->lon = wps[0].lon;
        out->heading = 0;
        out->seg_index = 0;
        return 1;
    }
    double cum = 0.0;
    for (int i = 0; i < n - 1; i++) {
        double seg_len = gc_distance(wps[i].lat, wps[i].lon, wps[i+1].lat, wps[i+1].lon);
        if (cum + seg_len >= distance || i == n - 2) {
            double f = seg_len > 0 ? (distance - cum) / seg_len : 0.0;
            if (f < 0) f = 0;
            if (f > 1) f = 1;
            gc_interpolate(wps[i].lat, wps[i].lon, wps[i+1].lat, wps[i+1].lon, f, &out->lat, &out->lon);
            out->heading = bearing(wps[i].lat, wps[i].lon, wps[i+1].lat, wps[i+1].lon);
            out->seg_index = i;
            return 1;
        }
        cum += seg_len;
    }
    /* 兜底：末点 */
    out->lat = wps[n-1].lat;
    out->lon = wps[n-1].lon;
    out->heading = 0;
    out->seg_index = n - 2;
    return 1;
}

/* === 飞行高度剖面(爬升→巡航→下降) ===
 *
 * 梯形剖面：爬升段(0→flight_alt) + 巡航段(flight_alt) + 下降段(flight_alt→0)。
 * 爬升/下降率从 params 取(<=0 回退默认 5 m/s)，据此推算爬升/下降所需距离。
 * 短航线时爬升+下降距离超过总长，则各占一半、无巡航段。
 * VTOL(params->vtol_capable 非0)：直接返回 flight_alt，垂直段由调用方处理。 */
double compute_alt_profile(double traveled, double total_dist,
                           double flight_alt, double speed_ms,
                           double *vrate_out, const AltProfileParams *params)
{
    if (vrate_out) *vrate_out = 0.0;

    /* VTOL：巡航恒高，垂直起飞/降落由调用方显式处理 */
    if (params && params->vtol_capable)
        return flight_alt;

    /* 退化场景：无距离/无高度/无速度 → 返回巡航高度(恒定) */
    if (total_dist <= 0.0 || flight_alt <= 0.0 || speed_ms <= 0.0)
        return flight_alt;

    /* 爬升/下降率：从 params 取，<=0 回退默认 5 m/s */
    double climb_vrate   = (params && params->climb_rate   > 0) ? params->climb_rate   : 5.0;
    double descent_vrate = (params && params->descent_rate > 0) ? params->descent_rate : 5.0;

    /* 爬升耗时(秒) → 爬升距离(米) = 耗时 * 速度 */
    double climb_dist   = (flight_alt / climb_vrate)   * speed_ms;
    double descent_dist = (flight_alt / descent_vrate) * speed_ms;

    /* 短航线：爬升+下降距离超过总长 → 各占一半，无巡航 */
    if (climb_dist + descent_dist > total_dist) {
        climb_dist = descent_dist = total_dist / 2.0;
    }

    if (traveled < climb_dist) {
        /* 爬升阶段：0 → flight_alt */
        double p = climb_dist > 0.0 ? traveled / climb_dist : 1.0;
        if (vrate_out) *vrate_out = climb_vrate;
        return flight_alt * p;
    } else if (traveled > total_dist - descent_dist) {
        /* 下降阶段：flight_alt → 0 */
        double remaining = total_dist - traveled;
        if (remaining < 0.0) remaining = 0.0;
        double p = descent_dist > 0.0 ? remaining / descent_dist : 0.0;
        if (vrate_out) *vrate_out = -descent_vrate;
        return flight_alt * p;
    } else {
        /* 巡航阶段 */
        return flight_alt;
    }
}

/* === 性能包线校验 ===
 *
 * 校验 flight_alt/flight_speed 是否在速度-高度包线 [{alt,v_min,v_max},...] 内。
 * 找到 alt 最接近 flight_alt 的条目，检查 v_min<=speed<=v_max。
 * envelope_json 为空/NULL/无效时返回 1(跳过校验)。
 * 返回: 1=通过(或跳过), 0=超出包线(out_msg 填充原因) */
int validate_perf_envelope(const char *envelope_json,
                           double flight_alt, double flight_speed,
                           char *out_msg, size_t msg_len)
{
    if (out_msg && msg_len > 0) out_msg[0] = '\0';
    if (!envelope_json || !envelope_json[0]) return 1;  /* 无包线，跳过 */

    cJSON *arr = cJSON_Parse(envelope_json);
    if (!arr || !cJSON_IsArray(arr)) {
        if (arr) cJSON_Delete(arr);
        return 1;  /* 无效 JSON，跳过 */
    }
    int n = cJSON_GetArraySize(arr);
    if (n == 0) { cJSON_Delete(arr); return 1; }

    /* 找 alt 最接近 flight_alt 的条目 */
    int best_idx = 0;
    double best_diff = -1.0;
    for (int i = 0; i < n; i++) {
        cJSON *it = cJSON_GetArrayItem(arr, i);
        cJSON *jalt = cJSON_GetObjectItem(it, "alt");
        if (!jalt) continue;
        double diff = fabs(jalt->valuedouble - flight_alt);
        if (best_diff < 0 || diff < best_diff) {
            best_diff = diff;
            best_idx = i;
        }
    }

    cJSON *best = cJSON_GetArrayItem(arr, best_idx);
    cJSON *jalt  = cJSON_GetObjectItem(best, "alt");
    cJSON *jvmin = cJSON_GetObjectItem(best, "v_min");
    cJSON *jvmax = cJSON_GetObjectItem(best, "v_max");
    int ok = 1;
    if (jalt && jvmin && jvmax) {
        double alt = jalt->valuedouble;
        double vmin = jvmin->valuedouble;
        double vmax = jvmax->valuedouble;
        if (flight_speed < vmin || flight_speed > vmax) {
            if (out_msg) snprintf(out_msg, msg_len,
                "超出性能包线：高度%.0fm处速度范围为%.0f~%.0f m/s，当前%.0f m/s",
                alt, vmin, vmax, flight_speed);
            ok = 0;
        }
    }
    cJSON_Delete(arr);
    return ok;
}
