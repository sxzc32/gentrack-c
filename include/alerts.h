/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 sxzc (xzc@example.com)
 */

#ifndef GENTRACK_ALERTS_H
#define GENTRACK_ALERTS_H

#include "track_generator.h"   /* Waypoint */

/* 告警阈值 */
#define ALERT_DEVIATION_M       30000.0   /* 航迹偏离航线 30km */
#define ALERT_OVERSPEED_RATIO   1.05      /* 航速高于计划设定 5% */
#define ALERT_OVERALT_RATIO     1.05      /* 飞行高度高于计划设定 5% */
#define ALERT_INTERRUPT_S       10.0      /* 航迹中断 10 秒 */
#define ALERT_SEP_HORIZONTAL_M  10000.0   /* 水平间隔 10km */
#define ALERT_SEP_VERTICAL_M    300.0     /* 垂直间隔 300m */

/* 活跃航迹位置（共享注册表，供跨航迹间隔检测与中断检测使用） */
typedef struct {
    int    valid;            /* 是否有效(航迹在飞) */
    int    plan_id;
    char   callsign[32];
    char   icao24[16];
    double lat;
    double lon;
    double alt;              /* 米 */
    double vel;              /* m/s */
    double ts;               /* 最新报文时间戳(秒) */
    int    flight_altitude;  /* 计划指定高度 */
    int    flight_speed;     /* 计划指定速度 */
    const Waypoint *wps;     /* 航线航点(指向调用方内存) */
    int    n_wp;
} TrackPosition;

/* 注册/更新某飞行计划的当前位置（航迹生成线程每产生一个点调用一次）。
 * wps 指向的内存需在航迹运行期间保持有效（由调用方持有）。 */
void alerts_update_position(int plan_id, const char *callsign, const char *icao24,
                            double lat, double lon, double alt, double vel, double ts,
                            int flight_altitude, int flight_speed,
                            const Waypoint *wps, int n_wp);

/* 注销某飞行计划位置（航迹停止/结束时调用） */
void alerts_unregister(int plan_id);

/* 单航迹告警检测（偏离/超速/过高/低空），在航迹生成线程内逐点调用。
 * vrate: 当前垂直速率(m/s，上升为正)，用于区分爬升/下降阶段——
 *        起飞爬升和降落下降时的低空是正常现象，|vrate|>0.5 时跳过低空告警。
 * 返回当前是否有任意活跃告警(1=有,0=无)。 */
int alert_check_track(int plan_id, double lat, double lon, double alt, double vel,
                      double vrate,
                      int flight_altitude, int flight_speed,
                      const Waypoint *wps, int n_wp);

/* 航迹被停止/终止时触发中断告警(供 track_generator 调用) */
void alert_fire_interrupt(int plan_id, const char *callsign,
                          double lat, double lon, double alt);

/* 实时空域入侵检测(供 mqtt on_message 调用，无 plan_id)。
 * 用 icao24 维护内存状态：进入时创建告警，离开时恢复告警。
 * 禁飞区→critical(flight_plan_id=NULL), 限飞区→warning */
void alert_check_airspace_realtime(const char *icao24, const char *callsign,
                                   double lat, double lon, double alt);

/* 启动/停止后台监控线程（跨航迹间隔检测 + 航迹中断检测） */
int  alerts_monitor_start(void);
void alerts_monitor_stop(void);

/* 生成当前所有活跃告警的 JSON 快照(供 WS 新连接初始化推送)。
 * 返回 malloc 的 JSON 字符串，调用方负责 free。 */
char *alert_active_snapshot(void);

#endif /* GENTRACK_ALERTS_H */
