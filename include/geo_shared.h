/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 sxzc (xzc@example.com)
 */

#ifndef GENTRACK_GEO_SHARED_H
#define GENTRACK_GEO_SHARED_H

/* geo_shared.h —— 共享大圆几何工具
 *
 * 提取自 track_generator.c / alerts.c 的重复几何函数，并新增仿真专用的
 * route_length / project_along_route（移植自前端 geo.js，保证前后端算法一致）。
 * track_generator.c / alerts.c / sim_engine.c 共用本模块。
 */

#include "track_generator.h"   /* Waypoint 类型 */

#define GEO_R_EARTH 6371000.0

/* 角度/弧度转换 */
double geo_deg2rad(double d);
double geo_rad2deg(double r);

/* 两点间大圆距离(米)，haversine 公式 */
double gc_distance(double lat1, double lon1, double lat2, double lon2);

/* 沿大圆按比例 f∈[0,1] 插值，结果写入 out_lat/out_lon */
void gc_interpolate(double lat1, double lon1, double lat2, double lon2,
                    double f, double *out_lat, double *out_lon);

/* 航向角(度,0=正北顺时针) p1->p2 */
double bearing(double lat1, double lon1, double lat2, double lon2);

/* 从起点按指定航向飞行 distance 米的终点坐标(大圆公式) */
void destination_point(double lat, double lon, double bearing_deg,
                       double distance_m, double *out_lat, double *out_lon);

/* 解析 waypoints JSON 数组 [{lat,lon,alt},...]，返回解析数量 */
int parse_waypoints(const char *json, Waypoint *wps, int max);

/* === 仿真专用（移植自前端 geo.js:53-92） === */

/* 累加大圆距离(米) */
double route_length(const Waypoint *wps, int n);

/* 沿航线行进 distance 米的位置。超出总长返回末点。
 * 返回 1=成功, 0=参数错误 */
typedef struct {
    double lat, lon, heading;
    int    seg_index;
} RouteProj;
int project_along_route(const Waypoint *wps, int n, double distance, RouteProj *out);

/* === 飞行高度剖面(爬升→巡航→下降) ===
 *
 * 根据已飞行距离计算当前飞行高度，模拟起飞爬升、巡航、降落下降全过程，
 * 使前端显示的"当前飞行高度"随航程动态变化(而非恒定的 flight_altitude)。
 *
 * 剖面模型(梯形，固定翼)：
 *   - 爬升段：从 0 线性升至 flight_alt，耗时 flight_alt/climb_rate，距离=耗时*speed
 *   - 巡航段：保持 flight_alt
 *   - 下降段：从 flight_alt 线性降至 0，距离与爬升段对称
 *   - 短航线(爬升+下降距离>总长)：爬升/下降各占一半，无巡航
 *
 * VTOL(旋翼垂直起降)：
 *   - params->vtol_capable 非0时直接返回 flight_alt(vrate=0)，
 *     垂直起飞/降落段由调用方(track_generator/sim_engine)显式处理。
 *
 * 参数:
 *   traveled    已飞行距离(米)
 *   total_dist  航线总长(米)
 *   flight_alt  巡航高度(米)
 *   speed_ms    巡航速度(m/s)
 *   vrate_out   输出当前垂直速率(m/s，上升为正)，可为 NULL
 *   params      性能参数(climb_rate/descent_rate/vtol_capable)，可为 NULL(按默认5m/s固定翼)
 * 返回: 当前高度(米) */
typedef struct {
    double climb_rate;     /* <=0 时回退到默认 5 m/s */
    double descent_rate;   /* <=0 时回退到默认 5 m/s */
    int    vtol_capable;   /* 非0时返回巡航恒高(垂直段由调用方处理) */
} AltProfileParams;

double compute_alt_profile(double traveled, double total_dist,
                           double flight_alt, double speed_ms,
                           double *vrate_out, const AltProfileParams *params);

/* === 性能包线校验 ===
 *
 * 校验 flight_alt/flight_speed 是否在速度-高度包线内。
 * envelope_json: "[{alt,v_min,v_max},...]"
 * 找到 alt 最接近 flight_alt 的条目(允许线性插值)，检查 v_min<=speed<=v_max。
 * envelope_json 为空/NULL/无效时返回 1(跳过校验)。
 * 返回: 1=通过(或跳过), 0=超出包线(out_msg 填充原因) */
int validate_perf_envelope(const char *envelope_json,
                           double flight_alt, double flight_speed,
                           char *out_msg, size_t msg_len);

#endif /* GENTRACK_GEO_SHARED_H */
