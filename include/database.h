/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 sxzc (xzc@example.com)
 */

#ifndef GENTRACK_DATABASE_H
#define GENTRACK_DATABASE_H

#include "config.h"
#include <libpq-fe.h>

/* 全局数据库连接（单连接，便于演示；多线程下用连接池更佳） */
typedef struct {
    PGconn *conn;
} Database;

/* 初始化连接 */
int  database_init(const DbConfig *cfg);
void database_close(void);
PGconn *database_conn(void);

/* ---------- 用户 ---------- */
/* 注册：成功返回 0，用户名已存在返回 -2，其它错误 -1 */
int db_user_register(const char *username, const char *password,
                     const char *display_name, const char *email,
                     const char *phone, int *out_id);
/* 登录校验：成功返回 0 并填出 user_id，密码错误 -3，用户不存在 -4 */
int db_user_login(const char *username, const char *password, int *out_id);
/* 查询用户信息（不含密码），返回 JSON 字符串，caller 释放 */
char *db_user_get(int user_id);
/* 更新用户信息（display_name/email/phone），可选更新密码 */
int db_user_update(int user_id, const char *display_name,
                   const char *email, const char *phone,
                   const char *new_password);

/* ---------- 航线 ---------- */
/* waypoints_json 为 JSON 数组字符串：[{lat,lon,alt},...] */
int db_route_create(const char *name, const char *description,
                    const char *waypoints_json, int user_id, int *out_id);
char *db_route_list(int user_id);      /* 当前用户的航线列表 */
char *db_route_get(int id);
int db_route_update(int id, const char *name, const char *description,
                    const char *waypoints_json);
int db_route_delete(int id);

/* ---------- 空域 ---------- */
/* polygon_json 为 JSON 数组字符串：[{lat,lon},...]
 * type: "prohibited"(禁飞区) / "restricted"(限制区) / "danger"(危险区)，NULL 默认 restricted
 * start_time/end_time 为 'YYYY-MM-DD HH:MM:SS' 字符串；end_time 为 NULL/空串时写 NULL */
int db_airspace_create(const char *name, const char *description, const char *type,
                       const char *polygon_json, const char *start_time,
                       const char *end_time, int user_id, int *out_id);
char *db_airspace_list(int user_id);   /* user_id<=0 返回全部 */
char *db_airspace_get(int id);
/* end_time 语义：传 NULL 表示不更新该字段；传空串 "" 表示清除(置 NULL)；传非空串表示更新 */
int db_airspace_update(int id, const char *name, const char *description, const char *type,
                       const char *polygon_json, const char *start_time,
                       const char *end_time);
int db_airspace_delete(int id);
/* 禁飞区检查：检查 waypoints_json 中是否有航点落入当前生效的禁飞区(type='prohibited')。
 * waypoints_json: "[{lat,lon,alt},...]"
 * 返回: 1=命中禁飞区(out_msg 填充冲突描述), 0=无冲突, <0=错误 */
int db_airspace_check_prohibited(const char *waypoints_json, char *out_msg, size_t msg_len);
/* 实时空域违规检查：检查单个位置点是否落入当前生效的禁飞区或限飞区。
 * 返回: 0=无冲突, 1=禁飞区(prohibited), 2=限飞区(restricted), <0=错误
 * out_as_id/out_name: 填充命中的空域 ID 和名称 */
int db_airspace_check_violation(double lat, double lon,
                                int *out_as_id, char *out_name, size_t name_len);

/* ---------- 飞行器 ---------- */
/* 飞行器性能参数聚合(避免 create/update 函数签名爆炸)。
 * update 时：数值 <=0 或 perf_envelope 空串表示不更新对应列。 */
typedef struct {
    int    max_altitude;
    int    max_speed;
    double climb_rate;          /* m/s, 默认5 */
    double descent_rate;        /* m/s, 默认5 */
    double turn_rate;           /* deg/s, 仅存储 */
    int    vtol_capable;        /* 0/1 */
    double vert_climb_rate;     /* m/s, VTOL用 */
    int    endurance_sec;
    int    max_range_km;
    double payload_kg;
    char   perf_envelope[8192]; /* JSON 串 "[{alt,v_min,v_max},...]"，空串=无包线 */
} AircraftPerf;

/* 飞行计划详情(track_start / sim_build_plan_ctx 用，一次性 JOIN 取出全部字段)。
 * hover_point_idx: -1=不悬停(对应 DB NULL) */
typedef struct {
    char   plan_name[64];
    int    aircraft_id;
    int    route_id;
    char   start_time[32];
    char   icao24[16];
    char   callsign[32];
    char   aircraft_category[32];
    int    max_altitude;
    int    max_speed;
    int    flight_altitude;
    int    flight_speed;
    char   waypoints[8192];
    char   direction[16];
    /* 性能参数(新增) */
    double climb_rate;
    double descent_rate;
    double vert_climb_rate;
    int    vtol_capable;
    /* 悬停(新增) */
    int    hover_point_idx;     /* -1=不悬停 */
    int    hover_duration;
    int    heading;              /* 自定义航向(-1=自动计算,0-359=自定义) */
} PlanDetail;

int db_aircraft_create(const char *icao24, const char *callsign,
                       const char *aircraft_type, const char *aircraft_category,
                       const char *registration,
                       const AircraftPerf *perf, int user_id, int *out_id);
char *db_aircraft_list(int user_id);
char *db_aircraft_get(int id);
int db_aircraft_update(int id, const char *callsign, const char *aircraft_type,
                       const char *aircraft_category, const char *registration,
                       const AircraftPerf *perf);
int db_aircraft_delete(int id);
/* 取某飞行器的 perf_envelope 原始 JSON 字符串，caller 释放。无包线返回 strdup("") */
char *db_aircraft_get_envelope(int aircraft_id);
/* 取某飞行器的 aircraft_category 到 out_cat，返回 0=成功 */
int db_aircraft_get_category(int aircraft_id, char *out_cat, size_t s);

/* ---------- 飞行计划 ---------- */
/* status: created / running / stopped / terminated / finished
 * direction: "forward"(正向,航点1→N) / "reverse"(反向,航点N→1)，NULL/空按 forward */
int db_plan_create(const char *name, int aircraft_id, int route_id,
                   const char *start_time, int flight_altitude, int flight_speed,
                   const char *direction,
                   int hover_point_idx, int hover_duration,
                   int user_id, int *out_id);
int db_plan_update_status(int id, const char *status);
/* 启动 fail-safe：把所有 status='running' 的计划重置为 'stopped'。
 * 后端重启后内存线程已丢失，DB 残留的 running 会变成"幽灵计划"(无线程但显示运行中)。
 * 返回受影响行数，<0=错误 */
int db_plan_reset_stale_running(void);
/* 调度：更新 start_time 并置 status='scheduled'（仅 created/scheduled 可调度） */
int db_plan_update_schedule(int id, const char *start_time);
/* 取消调度：status 回 'created'（保留 start_time） */
int db_plan_unschedule(int id);
/* 查询所有 status='scheduled' 计划，返回 JSON 数组 [{id, start_epoch}]，caller 释放 */
char *db_plan_list_scheduled(void);
/* 原子抢占：UPDATE status='running' WHERE id=? AND status='scheduled' RETURNING id
 * 返回 1=抢占成功可 track_start，0=已被抢占，<0=错误 */
int db_plan_claim_scheduled(int id);
char *db_plan_list(int user_id);
char *db_plan_get(int id);
/* 查询某飞行计划详情(含飞行器性能+悬停参数，用于航迹生成)。
 * 返回 0=成功(out 填充)，-1=不存在/错误 */
int db_plan_get_detail(int plan_id, PlanDetail *out);
int db_plan_delete(int id);
/* 更新计划属性(协调调度用)。heading: -1=置 NULL(自动), 0-359=自定义值。
 * direction: NULL/空按 forward。返回 0=成功, -1=错误 */
int db_plan_update(int id, int flight_altitude, int flight_speed,
                   const char *direction, int heading);

/* ---------- ADSB 报文 ---------- */
/* 插入一条生成的(send) ADSB 报文到 adsb_messages 表 */
int db_adsb_insert(int flight_plan_id, const char *icao24, const char *callsign,
                   double lat, double lon, double alt, double vel,
                   double heading, double vrate, double ts,
                   const char *raw, const char *direction);
/* 插入一条接收的(recv) ADSB 报文到 adsb_messages_recv 表 */
int db_adsb_insert_recv(const char *icao24, const char *callsign,
                        double lat, double lon, double alt, double vel,
                        double heading, double vrate, double ts,
                        const char *raw);
/* 查询生成的(send)报文: 按飞行计划 */
char *db_adsb_list(int flight_plan_id, int limit);
/* 查询生成的(send)最近报文 */
char *db_adsb_list_recent(int limit);
/* 查询每个 flight_plan_id 的最新一条报文(用于显示已结束计划的最后位置) */
char *db_adsb_list_latest(void);
/* 查询接收的(recv)最近报文 */
char *db_adsb_list_recv_recent(int limit);

/* ---------- 预警 ---------- */
/* 创建告警记录(status=active)，返回新建记录 id 到 *out_id(可为NULL) */
int db_alert_create(int flight_plan_id, const char *type, const char *severity,
                    const char *message, double lat, double lon, double alt, int *out_id);
/* 将某飞行计划+类型的活跃告警标记为已恢复(status=resolved, resolved_at=now) */
int db_alert_resolve(int flight_plan_id, const char *type);
/* 按 ID 将告警标记为已恢复(用于实时告警 flight_plan_id IS NULL 的场景) */
int db_alert_resolve_by_id(int alert_id);
/* 将所有仿真活跃告警(flight_plan_id IS NOT NULL AND status=active)标记恢复,服务重启兜底,返回影响行数 */
int db_alert_resolve_all_sim_active(void);
/* 同 db_adsb_list 但 ORDER BY timestamp ASC(仿真回放模式用,避免反转10w条) */
char *db_adsb_list_asc(int flight_plan_id, int limit);
/* 仿真专用: 只查 lat/lon/alt/vel/heading/timestamp, 用窗口函数均匀采样到 limit 条,
 * 避免加载全量 raw_message(每条~200B hex)阻塞全局 DB 互斥锁导致 HTTP 超时 */
char *db_adsb_list_for_sim(int flight_plan_id, int limit);
/* 仿真专用: 一次性 JOIN 取出构建 SimPlanCtx 所需全部字段(含性能+悬停)。
 * 返回 0=成功(out 填充)，-1=不存在/错误 */
int db_plan_get_sim_detail(int plan_id, PlanDetail *out);
/* 查询当前活跃告警(status=active)，返回 JSON 数组，caller 释放 */
char *db_alert_list_active(void);
/* 实时预警列表(flight_plan_id IS NULL，与飞行计划无关)，caller 释放 */
char *db_alert_list(int user_id);
/* 仿真告警列表(flight_plan_id IS NOT NULL，关联该用户飞行计划)，caller 释放 */
char *db_alert_list_sim(int user_id);

#endif /* GENTRACK_DATABASE_H */
