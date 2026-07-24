#ifndef GENTRACK_TRACK_GENERATOR_H
#define GENTRACK_TRACK_GENERATOR_H

#include "adsb_codec.h"

/* 航迹点 */
typedef struct {
    double lat;
    double lon;
    double alt;   /* 米 */
} Waypoint;

/* 启动飞行计划的航迹生成后台线程。
 *  - 解析航线 waypoints
 *  - 沿航线以 max_speed 插值，按 interval_ms 采样
 *  - 每个采样点：持久化到 adsb_messages（direction=send），
 *                通过 MQTT 发布，通过 WebSocket 推送给前端
 *  - 完成后将 flight_plans.status 置为 finished
 * 返回 0 成功（线程已启动），<0 失败。
 */
int track_start(int flight_plan_id);

/* 停止指定飞行计划的航迹生成（用于取消） */
void track_stop(int flight_plan_id);

/* 停止全部航迹生成（程序退出时调用） */
void track_stop_all(void);

#endif /* GENTRACK_TRACK_GENERATOR_H */
