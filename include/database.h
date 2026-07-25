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

/* ---------- 飞行器 ---------- */
int db_aircraft_create(const char *icao24, const char *callsign,
                       const char *aircraft_type, const char *aircraft_category,
                       const char *registration,
                       int max_altitude, int max_speed, int user_id, int *out_id);
char *db_aircraft_list(int user_id);
char *db_aircraft_get(int id);
int db_aircraft_update(int id, const char *callsign, const char *aircraft_type,
                       const char *aircraft_category, const char *registration,
                       int max_altitude, int max_speed);
int db_aircraft_delete(int id);

/* ---------- 飞行计划 ---------- */
/* status: created / running / stopped / terminated / finished */
int db_plan_create(const char *name, int aircraft_id, int route_id,
                   const char *start_time, int flight_altitude, int flight_speed,
                   int user_id, int *out_id);
int db_plan_update_status(int id, const char *status);
char *db_plan_list(int user_id);
char *db_plan_get(int id);
/* 查询某飞行计划对应的航线 waypoints 与飞行器信息（用于航迹生成） */
int db_plan_get_detail(int plan_id, char *out_icao24, size_t s1,
                       char *out_callsign, size_t s2,
                       int *out_max_speed, int *out_max_alt,
                       int *out_flight_altitude, int *out_flight_speed,
                       char *out_waypoints, size_t s3);
int db_plan_delete(int id);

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
/* 查询接收的(recv)最近报文 */
char *db_adsb_list_recv_recent(int limit);

/* ---------- 预警 ---------- */
/* 创建告警记录(status=active)，返回新建记录 id 到 *out_id(可为NULL) */
int db_alert_create(int flight_plan_id, const char *type, const char *severity,
                    const char *message, double lat, double lon, double alt, int *out_id);
/* 将某飞行计划+类型的活跃告警标记为已恢复(status=resolved, resolved_at=now) */
int db_alert_resolve(int flight_plan_id, const char *type);
/* 查询当前活跃告警(status=active)，返回 JSON 数组，caller 释放 */
char *db_alert_list_active(void);
char *db_alert_list(int user_id);

#endif /* GENTRACK_DATABASE_H */
