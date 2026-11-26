/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 sxzc (xzc@example.com)
 */

#ifndef GENTRACK_SIM_ENGINE_H
#define GENTRACK_SIM_ENGINE_H

/* sim_engine.h —— 飞行仿真引擎
 *
 * 将原纯前端 Simulation.vue 的位置计算/冲突预扫描/空域入侵检测整体迁移到后端：
 *   - 每用户独立会话(SimSession)，按 user_id 索引，互不干扰
 *   - 单引擎线程遍历所有会话，推进虚拟时钟(100ms) + 检测告警(500ms) + GC(60s)
 *   - 两类仿真告警都写 alerts 表(flight_plan_id 非 NULL)：
 *       1) plan-vs-plan 间隔冲突(水平<10km 且 高度差<300m) → sep_horizontal/critical
 *       2) 空域入侵(禁飞区/限飞区) → airspace_prohibited/critical 或 airspace_restricted/warning
 *   - 与真实航迹(track_generator/alerts)严格隔离：仿真绝不调 track_start/alerts_update_position
 *
 * 几何函数复用 geo_shared.h(gc_distance/gc_interpolate/bearing/parse_waypoints/
 * route_length/project_along_route)，DB 函数复用 db_plan_get_sim_detail/db_adsb_list_asc/
 * db_airspace_check_violation/db_alert_create/db_alert_resolve。
 */

#include "track_generator.h"   /* Waypoint */
#include <pthread.h>
#include <time.h>

#define SIM_MAX_SESSIONS        64     /* 同时活跃用户上限 */
#define SIM_MAX_PLANS_PER_SESS  64
#define SIM_MAX_WAYPOINTS      256
#define SIM_MAX_CONFLICTS      256
#define SIM_MAX_HISTORY      2000      /* 仿真回放历史点上限, 配合 db_adsb_list_for_sim 均匀采样 */
#define SIM_DAY_S            86400
#define SIM_CONFLICT_HORZ_M  10000.0   /* 与 alerts.h ALERT_SEP_HORIZONTAL_M 一致 */
#define SIM_CONFLICT_VERT_M    300.0   /* 与 alerts.h ALERT_SEP_VERTICAL_M 一致 */
#define SIM_PRESCAN_STEP_S     30.0
#define SIM_SESSION_TIMEOUT_S 1800     /* 30min 无活动回收 */

/* 仿真告警类型索引(active_alerts 第二维) */
enum {
    SIM_AT_SEP_H = 0,           /* 间隔冲突(critical)，仅在 min(plan_a,plan_b) 侧写 */
    SIM_AT_AIR_PROHIBITED = 1,  /* 禁飞区入侵(critical) */
    SIM_AT_AIR_RESTRICTED = 2,  /* 限飞区入侵(warning) */
    SIM_AT_COUNT = 3
};

/* 单个航迹点(回放模式的历史点 / 计算输出的当前位置) */
typedef struct {
    double lat, lon, alt, vel, heading, ts;
} SimPoint;

/* 实时调度指令类型(用户在仿真播放中实时下达的ATC指令) */
enum {
    SIM_DISP_NONE = 0,       /* 无调度 */
    SIM_DISP_SPEED,          /* 设置巡航速度(km/h) */
    SIM_DISP_ALT,            /* 设置巡航高度(m) */
    SIM_DISP_HOLD,           /* 原地等待N秒 */
    SIM_DISP_DIRECT_TO_WP,   /* 直飞指定航点(跳过中间航点) */
    SIM_DISP_TERMINATE,      /* 终止飞行 */
    SIM_DISP_CANCEL,         /* 取消所有调度，恢复原计划 */
    SIM_DISP_HEADING         /* 按指定航向飞行(偏离航线) */
};

/* 单个计划的上下文(buildContext 的 C 版本) */
typedef struct {
    int    plan_id;
    int    route_id;
    int    aircraft_id;
    int    flight_altitude;
    int    flight_speed;
    char   direction[16];        /* forward / reverse */
    char   plan_name[64];
    char   callsign[32];
    char   icao24[16];
    char   aircraft_category[32];
    int    mode;                 /* 0=projection 1=replay */
    Waypoint wps[SIM_MAX_WAYPOINTS];
    int    n_wp;
    double route_len;            /* 米 */
    SimPoint *history;           /* replay 模式历史点(动态分配) */
    int    history_len;
    double bar_start_sec;        /* 当天 0 点起的秒数 [0,86400) */
    double bar_duration_sec;     /* 飞行时长(秒) */
    int    color_idx;
    char   color_hex[8];         /* "#67c23a" */
    /* 性能参数(来自飞行器表，投影模式高度剖面用) */
    double climb_rate;           /* m/s, <=0 回退默认 5 */
    double descent_rate;         /* m/s, <=0 回退默认 5 */
    double vert_climb_rate;      /* m/s, VTOL 垂直爬升率 */
    int    vtol_capable;         /* 0/1, VTOL 垂直起降 */
    /* 悬停(计划级触发) */
    int    hover_point_idx;      /* 悬停航点序号(0-based, -1=不悬停) */
    int    hover_duration;       /* 悬停时长(秒) */
    /* 预计算时段(投影模式用，避免每 tick 重复计算) */
    double vtol_takeoff_sec;     /* VTOL 起飞时长, 非 VTOL=0 */
    double vtol_landing_sec;     /* VTOL 降落时长, 非 VTOL=0 */
    double cruise_sec;           /* 巡航时长 = route_len / speed */
    double hover_sec;            /* 悬停时长(秒), 无悬停=0 */
    double hover_dist;           /* 起点到悬停航点累计距离(米) */
    /* === 实时调度状态(播放中由用户ATC指令动态修改，基于时刻的纯函数设计) === */
    int    disp_terminated;      /* 1=已终止(提前结束飞行) */
    double disp_speed_kmh;       /* SET_SPEED: 目标速度(km/h), 0=使用计划值 */
    double disp_alt_m;           /* SET_ALT: 目标高度(m), 0=使用计划值 */
    /* HOLD: 在指定时刻起于固定点等待N秒 */
    double disp_hold_vt;         /* 等待起始虚拟时刻(当天秒), 0=无 */
    double disp_hold_sec;        /* 等待时长(秒) */
    double disp_hold_lat;        /* 等待位置 */
    double disp_hold_lon;
    /* DIRECT_TO_WP: 从某时刻起从当前位置直飞目标航点 */
    double disp_direct_vt;       /* 直飞起始虚拟时刻, 0=无 */
    int    disp_direct_wp;       /* 目标航点索引(0-based), -1=无 */
    double disp_direct_from_lat; /* 直飞起点(调度时的位置) */
    double disp_direct_from_lon;
    double disp_direct_total;    /* 直飞总距离(米) */
    double disp_direct_route_d;  /* 目标航点在原航线上的累计距离(米), 接续飞行用 */
    /* HEADING: 从指定时刻起按指定航向飞行(偏离航线) */
    double disp_heading_vt;      /* 航向调度起始虚拟时刻(当天秒), 0=无 */
    double disp_heading_val;     /* 目标航向(度, 0-359) */
    double disp_heading_from_lat;/* 调度时飞机位置(起点) */
    double disp_heading_from_lon;
    char   disp_note[64];        /* 调度备注(推送前端显示) */
} SimPlanCtx;

/* 冲突段(scanPair 的 C 版本) */
typedef struct {
    int    plan_a, plan_b;
    char   name_a[64], name_b[64];
    char   color_a[8], color_b[8];
    double start_sec, end_sec;
    double min_dist, min_alt_diff;
    double duration_sec;
} SimConflict;

/* 活跃告警去重状态(内存) */
typedef struct {
    int    active;
    int    paired_plan_id;       /* sep_h: 对侧 plan_id */
    char   airspace_name[128];   /* 空域告警: 命中的空域名 */
    int    airspace_id;
    double last_seen_vt;         /* 最后一次检测到告警的虚拟时刻(秒)
                                  * 宽限期机制: 高倍速下500ms检测周期对应
                                  * 大量虚拟时间，冲突可能在两个检测点间
                                  * 短暂消失。宽限期避免告警被立即解除。 */
} SimActiveAlert;

/* 用户仿真会话 */
typedef struct {
    int             in_use;
    int             user_id;
    pthread_mutex_t mtx;         /* 每会话独立锁，API 线程与引擎线程竞争 */
    SimPlanCtx      plans[SIM_MAX_PLANS_PER_SESS];
    int             n_plans;
    int             playing;
    int             speed;
    double          virtual_time;
    double          last_real_ts;  /* 上次推进的 wall clock(秒) */
    SimConflict     conflicts[SIM_MAX_CONFLICTS];
    int             n_conflicts;
    SimActiveAlert  active_alerts[SIM_MAX_PLANS_PER_SESS][SIM_AT_COUNT];
    time_t          last_active;   /* GC 用 */
} SimSession;

/* select 接口的入参(由 HTTP handler 解析 JSON 后填充) */
typedef struct {
    int  plan_id;
    char start_time[32];         /* "YYYY-MM-DD HH:MM:SS" 或空串(用 plan.start_time) */
} SimSelectItem;

/* ---------- 启停(由 main.c 调用) ---------- */
/* 启动仿真引擎线程，并调 db_alert_resolve_all_sim_active 清理重启残留。
 * 返回 0=成功, -1=失败 */
int  sim_engine_start(void);
void sim_engine_stop(void);

/* ---------- 会话 API(由 HTTP handler 调用) ---------- */
/* 替换式选择计划集：重建 plans[]，free 旧 history，resolve 旧告警。
 * start_times 可空(NULL 表示用 plan.start_time)。
 * 返回 0=成功, -1=参数/内存错误, -2=计划数超上限 */
int  sim_session_select(int user_id, const SimSelectItem *items, int n_items);

/* 播放：speed<=0 时保持原 speed；playing=1，重置 last_real_ts */
void sim_session_play(int user_id, int speed);
/* 暂停 */
void sim_session_pause(int user_id);
/* 重置：virtual_time=0 + 停 + resolve 所有仿真告警 */
void sim_session_reset(int user_id);
/* 跳转：vt 裁剪到 [0,SIM_DAY_S] */
void sim_session_seek(int user_id, double vt);
/* 调速 */
void sim_session_set_speed(int user_id, int speed);
/* 销毁会话：free history + resolve 告警 + in_use=0 */
void sim_session_clear(int user_id);

/* 触发冲突预扫描：同步返回 conflicts JSON 字符串(caller 释放)。
 * 失败返回 NULL。JSON 格式对齐前端 scanPair 输出。 */
char *sim_session_prescan(int user_id);

/* 主轮询端点：同步返回 state JSON 字符串(caller 释放)。
 * 包含 virtual_time/playing/speed/display_tracks/plan_bars/conflicts/alert_plan_ids。
 * 失败返回 NULL。 */
char *sim_session_state(int user_id);

/* ---------- 实时调度 API ---------- */
/* 对指定计划下达调度指令(由 HTTP handler 解析 JSON 后调用)。
 * cmd: SIM_DISP_*
 * 可选参数：
 *   speed_kmh   - SIM_DISP_SPEED 用(km/h)
 *   alt_m       - SIM_DISP_ALT 用(米)
 *   hold_sec    - SIM_DISP_HOLD 用(秒)
 *   wp_idx      - SIM_DISP_DIRECT_TO_WP 用(航点0-based索引)
 *   heading     - SIM_DISP_HEADING 用(度, 0-359)
 * 返回: 0=成功, -1=用户会话不存在, -2=plan_id 不在会话中, -3=参数错误 */
int sim_session_dispatch(int user_id, int plan_id, int cmd,
                         double speed_kmh, double alt_m,
                         double hold_sec, int wp_idx, double heading);

#endif /* GENTRACK_SIM_ENGINE_H */
