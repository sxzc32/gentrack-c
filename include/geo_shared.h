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

#endif /* GENTRACK_GEO_SHARED_H */
