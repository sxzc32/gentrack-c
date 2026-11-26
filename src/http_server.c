/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 sxzc (xzc@example.com)
 */

/* http_server.c —— 基于 libmicrohttpd 的 REST API 服务 */

#define _GNU_SOURCE
#include "http_server.h"
#include "database.h"
#include "auth.h"
#include "adsb_codec.h"
#include "track_generator.h"
#include "geo_shared.h"
#include "mqtt_client.h"
#include "websocket_server.h"
#include "sim_engine.h"

#include <microhttpd.h>
#include <cJSON.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <math.h>
#include <time.h>

#define MAX_BODY (8 * 1024 * 1024)

/* 单连接状态：累积请求体 */
typedef struct {
    char  *body;
    size_t body_len;
    size_t body_cap;
} ConnState;

static struct MHD_Daemon *g_daemon = NULL;

/* ---------- 工具函数 ---------- */

static void add_cors_headers(struct MHD_Response *r)
{
    MHD_add_response_header(r, "Access-Control-Allow-Origin", "*");
    MHD_add_response_header(r, "Access-Control-Allow-Methods", "GET,POST,PUT,DELETE,OPTIONS");
    MHD_add_response_header(r, "Access-Control-Allow-Headers", "Content-Type,Authorization");
}

static char *wrap_json(int code, const char *msg, cJSON *data)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "code", code);
    cJSON_AddStringToObject(root, "message", msg ? msg : "");
    if (data) cJSON_AddItemToObject(root, "data", data);
    else      cJSON_AddNullToObject(root, "data");
    char *s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return s;
}

static struct MHD_Response *json_response(const char *json_str, int http_status, int *out_status)
{
    *out_status = http_status;
    struct MHD_Response *r = MHD_create_response_from_buffer(
        strlen(json_str), (void *)json_str, MHD_RESPMEM_MUST_COPY);
    add_cors_headers(r);
    MHD_add_response_header(r, "Content-Type", "application/json; charset=utf-8");
    return r;
}

static struct MHD_Response *ok_response(int *out_status, cJSON *data)
{
    char *s = wrap_json(200, "success", data);
    struct MHD_Response *r = json_response(s, 200, out_status);
    free(s);
    return r;
}

static struct MHD_Response *err_response(int http_status, int code,
                                         const char *msg, int *out_status)
{
    char *s = wrap_json(code, msg, NULL);
    struct MHD_Response *r = json_response(s, http_status, out_status);
    free(s);
    return r;
}

static int append_body(ConnState *st, const char *data, size_t len)
{
    if (st->body_len + len > MAX_BODY) return -1;
    if (st->body_len + len > st->body_cap) {
        size_t ncap = st->body_cap ? st->body_cap * 2 : 8192;
        while (ncap < st->body_len + len) ncap *= 2;
        char *nb = realloc(st->body, ncap);
        if (!nb) return -1;
        st->body = nb;
        st->body_cap = ncap;
    }
    memcpy(st->body + st->body_len, data, len);
    st->body_len += len;
    return 0;
}

/* 从 Authorization 头提取 token，返回 user_id，失败返回 <=0 */
static int auth_user(struct MHD_Connection *conn)
{
    const char *auth = MHD_lookup_connection_value(conn, MHD_HEADER_KIND, "Authorization");
    if (!auth) return 0;
    const char *p = auth;
    if (strncasecmp(p, "Bearer ", 7) == 0) p += 7;
    if (*p == '\0') return 0;
    return auth_verify_token(p);
}

/* 强制鉴权：失败返回错误响应，成功返回 user_id（>0） */
static int require_auth(struct MHD_Connection *conn, struct MHD_Response **out_resp, int *out_status)
{
    int uid = auth_user(conn);
    if (uid <= 0) {
        *out_resp = err_response(401, 401, "未登录或登录已过期", out_status);
        return 0;
    }
    return uid;
}

/* 解析 JSON 请求体；失败返回 NULL 并（若 out_resp 非空）写入错误响应 */
static cJSON *parse_json_body(ConnState *st, struct MHD_Response **out_resp, int *out_status)
{
    if (!st->body || st->body_len == 0) {
        if (out_resp) *out_resp = err_response(400, 400, "请求体为空", out_status);
        return NULL;
    }
    char *copy = malloc(st->body_len + 1);
    memcpy(copy, st->body, st->body_len);
    copy[st->body_len] = '\0';
    cJSON *root = cJSON_Parse(copy);
    free(copy);
    if (!root) {
        if (out_resp) *out_resp = err_response(400, 400, "JSON 格式错误", out_status);
        return NULL;
    }
    return root;
}

/* 取 JSON 字段字符串，缺失返回 NULL */
static const char *jstr(cJSON *o, const char *key)
{
    cJSON *j = cJSON_GetObjectItem(o, key);
    return (j && cJSON_IsString(j)) ? j->valuestring : NULL;
}
static int jint(cJSON *o, const char *key, int defv)
{
    cJSON *j = cJSON_GetObjectItem(o, key);
    return (j && cJSON_IsNumber(j)) ? j->valueint : defv;
}
/* 取 JSON 字段浮点数，缺失返回 defv */
static double jdbl(cJSON *o, const char *key, double defv)
{
    cJSON *j = cJSON_GetObjectItem(o, key);
    return (j && cJSON_IsNumber(j)) ? j->valuedouble : defv;
}
/* 取 JSON 字段布尔值，缺失返回 defv */
static int jbool(cJSON *o, const char *key, int defv)
{
    cJSON *j = cJSON_GetObjectItem(o, key);
    if (!j) return defv;
    if (cJSON_IsBool(j)) return cJSON_IsTrue(j) ? 1 : 0;
    if (cJSON_IsNumber(j)) return j->valueint != 0 ? 1 : 0;
    if (cJSON_IsString(j)) return (strcmp(j->valuestring, "true") == 0 ||
                                   strcmp(j->valuestring, "1") == 0) ? 1 : 0;
    return defv;
}

/* ---------- 路由处理 ---------- */

/* 用户注册 */
static struct MHD_Response *h_register(ConnState *st, int *out_status)
{
    cJSON *root = parse_json_body(st, NULL, out_status);
    struct MHD_Response *resp = NULL;
    if (!root) {
        resp = err_response(400, 400, "JSON 格式错误", out_status);
        return resp;
    }
    const char *username = jstr(root, "username");
    const char *password = jstr(root, "password");
    if (!username || !password) {
        cJSON_Delete(root);
        return err_response(400, 400, "用户名和密码不能为空", out_status);
    }
    char *hash = auth_hash_password(password);
    int id = 0;
    int rc = db_user_register(username, hash, jstr(root, "display_name"),
                              jstr(root, "email"), jstr(root, "phone"), &id);
    free(hash);
    cJSON_Delete(root);
    if (rc == -2) return err_response(409, 409, "用户名已存在", out_status);
    if (rc != 0)  return err_response(500, 500, "注册失败", out_status);
    cJSON *data = cJSON_CreateObject();
    cJSON_AddNumberToObject(data, "id", id);
    return ok_response(out_status, data);
}

/* 用户登录 */
static struct MHD_Response *h_login(ConnState *st, int *out_status)
{
    cJSON *root = parse_json_body(st, NULL, out_status);
    if (!root) return err_response(400, 400, "JSON 格式错误", out_status);
    const char *username = jstr(root, "username");
    const char *password = jstr(root, "password");
    if (!username || !password) {
        cJSON_Delete(root);
        return err_response(400, 400, "用户名和密码不能为空", out_status);
    }
    char *hash = auth_hash_password(password);
    int uid = 0;
    int rc = db_user_login(username, hash, &uid);
    free(hash);
    cJSON_Delete(root);
    if (rc == -4) return err_response(404, 404, "用户不存在", out_status);
    if (rc == -3) return err_response(401, 401, "密码错误", out_status);
    if (rc != 0)  return err_response(500, 500, "登录失败", out_status);

    char *token = auth_make_token(uid);
    cJSON *data = cJSON_CreateObject();
    cJSON_AddNumberToObject(data, "id", uid);
    cJSON_AddStringToObject(data, "token", token);
    free(token);
    return ok_response(out_status, data);
}

/* 获取当前用户信息 */
static struct MHD_Response *h_profile_get(struct MHD_Connection *conn, int *out_status)
{
    struct MHD_Response *resp = NULL;
    int uid = require_auth(conn, &resp, out_status);
    if (uid == 0) return resp;
    char *info = db_user_get(uid);
    if (!info) return err_response(404, 404, "用户不存在", out_status);
    cJSON *data = cJSON_Parse(info);
    free(info);
    return ok_response(out_status, data);
}

/* 更新当前用户信息 */
static struct MHD_Response *h_profile_update(ConnState *st, struct MHD_Connection *conn, int *out_status)
{
    struct MHD_Response *resp = NULL;
    int uid = require_auth(conn, &resp, out_status);
    if (uid == 0) return resp;
    cJSON *root = parse_json_body(st, &resp, out_status);
    if (!root) return resp;
    const char *new_pwd = jstr(root, "password");
    int rc = db_user_update(uid, jstr(root, "display_name"),
                            jstr(root, "email"), jstr(root, "phone"), new_pwd);
    cJSON_Delete(root);
    if (rc != 0) return err_response(500, 500, "更新失败", out_status);
    return ok_response(out_status, NULL);
}

/* ---------- 航线 ---------- */

static struct MHD_Response *h_route_create(ConnState *st, struct MHD_Connection *conn, int *out_status)
{
    struct MHD_Response *resp = NULL;
    int uid = require_auth(conn, &resp, out_status);
    if (uid == 0) return resp;
    cJSON *root = parse_json_body(st, &resp, out_status);
    if (!root) return resp;
    const char *name = jstr(root, "name");
    if (!name) { cJSON_Delete(root); return err_response(400, 400, "name 不能为空", out_status); }
    cJSON *wps = cJSON_GetObjectItem(root, "waypoints");
    char *wps_str = wps ? cJSON_PrintUnformatted(wps) : strdup("[]");
    int id = 0;
    int rc = db_route_create(name, jstr(root, "description"), wps_str, uid, &id);
    free(wps_str);
    cJSON_Delete(root);
    if (rc != 0) return err_response(500, 500, "创建失败", out_status);
    cJSON *data = cJSON_CreateObject();
    cJSON_AddNumberToObject(data, "id", id);
    return ok_response(out_status, data);
}

static struct MHD_Response *h_route_list(struct MHD_Connection *conn, int *out_status)
{
    struct MHD_Response *resp = NULL;
    int uid = require_auth(conn, &resp, out_status);
    if (uid == 0) return resp;
    const char *all = MHD_lookup_connection_value(conn, MHD_GET_ARGUMENT_KIND, "all");
    int query_uid = (all && strcmp(all, "1") == 0) ? 0 : uid;
    char *s = db_route_list(query_uid);
    if (!s) s = strdup("[]");
    cJSON *data = cJSON_Parse(s);
    free(s);
    return ok_response(out_status, data);
}

static struct MHD_Response *h_route_update(int id, ConnState *st, int *out_status)
{
    cJSON *root = parse_json_body(st, NULL, out_status);
    if (!root) return err_response(400, 400, "JSON 格式错误", out_status);
    char *wps_str = NULL;
    cJSON *wps = cJSON_GetObjectItem(root, "waypoints");
    if (wps) wps_str = cJSON_PrintUnformatted(wps);
    int rc = db_route_update(id, jstr(root, "name"), jstr(root, "description"), wps_str);
    free(wps_str);
    cJSON_Delete(root);
    if (rc != 0) return err_response(500, 500, "更新失败", out_status);
    return ok_response(out_status, NULL);
}

/* ---------- 空域 ---------- */

static struct MHD_Response *h_airspace_create(ConnState *st, struct MHD_Connection *conn, int *out_status)
{
    struct MHD_Response *resp = NULL;
    int uid = require_auth(conn, &resp, out_status);
    if (uid == 0) return resp;
    cJSON *root = parse_json_body(st, &resp, out_status);
    if (!root) return resp;
    const char *name = jstr(root, "name");
    const char *st_  = jstr(root, "start_time");
    cJSON *poly = cJSON_GetObjectItem(root, "polygon");
    if (!name || !st_ || !poly) {
        cJSON_Delete(root);
        return err_response(400, 400, "name/polygon/start_time 不能为空", out_status);
    }
    char *poly_str = cJSON_PrintUnformatted(poly);
    /* end_time: 缺省/空串 → NULL(写 NULL) */
    const char *et = jstr(root, "end_time");
    const char *end_time_arg = (et && et[0]) ? et : NULL;
    int id = 0;
    int rc = db_airspace_create(name, jstr(root, "description"), jstr(root, "type"),
                                poly_str, st_, end_time_arg, uid, &id);
    free(poly_str);
    cJSON_Delete(root);
    if (rc != 0) return err_response(500, 500, "创建空域失败", out_status);
    cJSON *data = cJSON_CreateObject();
    cJSON_AddNumberToObject(data, "id", id);
    return ok_response(out_status, data);
}

static struct MHD_Response *h_airspace_list(struct MHD_Connection *conn, int *out_status)
{
    struct MHD_Response *resp = NULL;
    int uid = require_auth(conn, &resp, out_status);
    if (uid == 0) return resp;
    /* ?all=1 返回所有用户的空域（用于飞行仿真叠加） */
    const char *all = MHD_lookup_connection_value(conn, MHD_GET_ARGUMENT_KIND, "all");
    int query_uid = (all && strcmp(all, "1") == 0) ? 0 : uid;
    char *s = db_airspace_list(query_uid);
    if (!s) s = strdup("[]");
    cJSON *data = cJSON_Parse(s);
    free(s);
    return ok_response(out_status, data);
}

static struct MHD_Response *h_airspace_update(int id, ConnState *st, int *out_status)
{
    cJSON *root = parse_json_body(st, NULL, out_status);
    if (!root) return err_response(400, 400, "JSON 格式错误", out_status);
    char *poly_str = NULL;
    cJSON *poly = cJSON_GetObjectItem(root, "polygon");
    if (poly) poly_str = cJSON_PrintUnformatted(poly);
    /* end_time 语义：字段缺失→不更新(NULL)；空串""→清除；非空→更新 */
    cJSON *et_item = cJSON_GetObjectItem(root, "end_time");
    const char *end_time_arg = NULL;  /* NULL=不更新 */
    if (et_item) {
        if (cJSON_IsString(et_item)) {
            end_time_arg = et_item->valuestring;  /* 空串或非空均透传 */
        } else if (cJSON_IsNull(et_item)) {
            end_time_arg = "";  /* 显式 null → 清除 */
        }
    }
    int rc = db_airspace_update(id, jstr(root, "name"), jstr(root, "description"),
                                jstr(root, "type"), poly_str, jstr(root, "start_time"), end_time_arg);
    free(poly_str);
    cJSON_Delete(root);
    if (rc != 0) return err_response(500, 500, "更新空域失败", out_status);
    return ok_response(out_status, NULL);
}

/* ---------- 飞行器 ---------- */

static struct MHD_Response *h_aircraft_create(ConnState *st, struct MHD_Connection *conn, int *out_status)
{
    struct MHD_Response *resp = NULL;
    int uid = require_auth(conn, &resp, out_status);
    if (uid == 0) return resp;
    cJSON *root = parse_json_body(st, &resp, out_status);
    if (!root) return resp;
    const char *icao = jstr(root, "icao24");
    if (!icao) { cJSON_Delete(root); return err_response(400, 400, "icao24 不能为空", out_status); }
    /* 聚合性能参数 */
    AircraftPerf perf = {0};
    perf.max_altitude    = jint(root, "max_altitude", 12000);
    perf.max_speed       = jint(root, "max_speed", 900);
    perf.climb_rate      = jdbl(root, "climb_rate", 5.0);
    perf.descent_rate    = jdbl(root, "descent_rate", 5.0);
    perf.turn_rate       = jdbl(root, "turn_rate", 3.0);
    perf.vtol_capable    = jbool(root, "vtol_capable", 0);
    perf.vert_climb_rate = jdbl(root, "vert_climb_rate", 5.0);
    perf.endurance_sec   = jint(root, "endurance_sec", 0);
    perf.max_range_km    = jint(root, "max_range_km", 0);
    perf.payload_kg      = jdbl(root, "payload_kg", 0.0);
    const char *env_str = jstr(root, "perf_envelope");
    if (env_str) snprintf(perf.perf_envelope, sizeof(perf.perf_envelope), "%s", env_str);

    int id = 0;
    int rc = db_aircraft_create(icao, jstr(root, "callsign"),
                                jstr(root, "aircraft_type"), jstr(root, "aircraft_category"),
                                jstr(root, "registration"),
                                &perf, uid, &id);
    cJSON_Delete(root);
    if (rc == -2) return err_response(409, 409, "icao24 已存在", out_status);
    if (rc != 0)  return err_response(500, 500, "创建失败", out_status);
    cJSON *data = cJSON_CreateObject();
    cJSON_AddNumberToObject(data, "id", id);
    return ok_response(out_status, data);
}

static struct MHD_Response *h_aircraft_list(struct MHD_Connection *conn, int *out_status)
{
    struct MHD_Response *resp = NULL;
    int uid = require_auth(conn, &resp, out_status);
    if (uid == 0) return resp;
    /* ?all=1 返回所有用户的飞行器（用于航迹监视/飞行计划名称解析） */
    const char *all = MHD_lookup_connection_value(conn, MHD_GET_ARGUMENT_KIND, "all");
    int query_uid = (all && strcmp(all, "1") == 0) ? 0 : uid;
    char *s = db_aircraft_list(query_uid);
    if (!s) s = strdup("[]");
    cJSON *data = cJSON_Parse(s);
    free(s);
    return ok_response(out_status, data);
}

static struct MHD_Response *h_aircraft_update(int id, ConnState *st, int *out_status)
{
    cJSON *root = parse_json_body(st, NULL, out_status);
    if (!root) return err_response(400, 400, "JSON 格式错误", out_status);
    /* 聚合性能参数(<=0/空串=不更新对应列) */
    AircraftPerf perf = {0};
    perf.max_altitude    = jint(root, "max_altitude", 0);
    perf.max_speed       = jint(root, "max_speed", 0);
    perf.climb_rate      = jdbl(root, "climb_rate", 0);
    perf.descent_rate    = jdbl(root, "descent_rate", 0);
    perf.turn_rate       = jdbl(root, "turn_rate", 0);
    perf.vtol_capable    = jbool(root, "vtol_capable", 0);
    perf.vert_climb_rate = jdbl(root, "vert_climb_rate", 0);
    perf.endurance_sec   = jint(root, "endurance_sec", 0);
    perf.max_range_km    = jint(root, "max_range_km", 0);
    perf.payload_kg      = jdbl(root, "payload_kg", 0);
    const char *env_str = jstr(root, "perf_envelope");
    if (env_str) snprintf(perf.perf_envelope, sizeof(perf.perf_envelope), "%s", env_str);

    int rc = db_aircraft_update(id, jstr(root, "callsign"),
                                jstr(root, "aircraft_type"), jstr(root, "aircraft_category"),
                                jstr(root, "registration"), &perf);
    cJSON_Delete(root);
    if (rc != 0) return err_response(500, 500, "更新失败", out_status);
    return ok_response(out_status, NULL);
}

/* ---------- 飞行计划 ---------- */

static struct MHD_Response *h_plan_create(ConnState *st, struct MHD_Connection *conn, int *out_status)
{
    struct MHD_Response *resp = NULL;
    int uid = require_auth(conn, &resp, out_status);
    if (uid == 0) return resp;
    cJSON *root = parse_json_body(st, &resp, out_status);
    if (!root) return resp;
    const char *name = jstr(root, "name");
    int aircraft_id = jint(root, "aircraft_id", 0);
    int route_id    = jint(root, "route_id", 0);
    int flight_alt  = jint(root, "flight_altitude", 3000);
    int flight_spd  = jint(root, "flight_speed", 200);
    const char *st_ = jstr(root, "start_time");
    const char *dir = jstr(root, "direction");   /* forward/reverse，缺省 forward */
    /* 悬停参数(旋翼类计划级触发) */
    int hover_idx = jint(root, "hover_point_idx", -1);
    int hover_dur = jint(root, "hover_duration", 0);
    if (!name || !st_ || aircraft_id <= 0) {
        cJSON_Delete(root);
        return err_response(400, 400, "name/aircraft_id/start_time 不能为空", out_status);
    }
    if (flight_alt <= 0 || flight_spd <= 0) {
        cJSON_Delete(root);
        return err_response(400, 400, "飞行高度和速度必须大于 0", out_status);
    }
    /* 性能包线校验：取飞行器的 perf_envelope，校验速度/高度是否在包线范围内 */
    char *env_json = db_aircraft_get_envelope(aircraft_id);
    if (env_json && env_json[0]) {
        char env_msg[256] = {0};
        if (!validate_perf_envelope(env_json, (double)flight_alt, (double)flight_spd,
                                    env_msg, sizeof(env_msg))) {
            free(env_json);
            cJSON_Delete(root);
            return err_response(400, 400, env_msg, out_status);
        }
    }
    free(env_json);
    int id = 0;
    int rc = db_plan_create(name, aircraft_id, route_id, st_, flight_alt, flight_spd, dir,
                            hover_idx, hover_dur, uid, &id);
    cJSON_Delete(root);
    if (rc != 0) return err_response(500, 500, "创建失败", out_status);
    cJSON *data = cJSON_CreateObject();
    cJSON_AddNumberToObject(data, "id", id);
    return ok_response(out_status, data);
}

static struct MHD_Response *h_plan_list(struct MHD_Connection *conn, int *out_status)
{
    struct MHD_Response *resp = NULL;
    int uid = require_auth(conn, &resp, out_status);
    if (uid == 0) return resp;
    /* ?all=1 返回所有用户的计划（用于航迹监视） */
    const char *all = MHD_lookup_connection_value(conn, MHD_GET_ARGUMENT_KIND, "all");
    int query_uid = (all && strcmp(all, "1") == 0) ? 0 : uid;
    char *s = db_plan_list(query_uid);
    if (!s) s = strdup("[]");
    cJSON *data = cJSON_Parse(s);
    free(s);
    return ok_response(out_status, data);
}

/* 启动飞行计划（生成航迹） */
static struct MHD_Response *h_plan_start(int id, int *out_status)
{
    char err_msg[256] = {0};
    int rc = track_start(id, err_msg, sizeof(err_msg));
    if (rc != 0) {
        /* -3=禁飞区冲突 → 403；其余 → 500 */
        int code = (rc == -3) ? 403 : 500;
        const char *msg = err_msg[0] ? err_msg : "航迹生成启动失败";
        return err_response(code, code, msg, out_status);
    }
    return ok_response(out_status, NULL);
}

/* 终止飞行计划 */
static struct MHD_Response *h_plan_terminate(int id, int *out_status)
{
    track_stop(id);
    db_plan_update_status(id, "terminated");
    return ok_response(out_status, NULL);
}

/* 停止飞行计划（终止运行中的航迹生成） */
static struct MHD_Response *h_plan_stop(int id, int *out_status)
{
    track_stop(id);
    db_plan_update_status(id, "stopped");
    return ok_response(out_status, NULL);
}

/* 调度飞行计划：写 start_time + status='scheduled'，由后台调度线程到点真实启动 */
static struct MHD_Response *h_plan_schedule(int id, ConnState *st, int *out_status)
{
    struct MHD_Response *resp = NULL;
    cJSON *root = parse_json_body(st, &resp, out_status);
    if (!root) return resp;
    const char *st_ = jstr(root, "start_time");
    if (!st_) {
        cJSON_Delete(root);
        return err_response(400, 400, "start_time 不能为空", out_status);
    }
    /* 校验 start_time 格式 'YYYY-MM-DD HH:MM:SS' 且不早于当前时间 */
    struct tm tmv = {0};
    char *ret = strptime(st_, "%Y-%m-%d %H:%M:%S", &tmv);
    if (!ret || *ret != '\0') {
        cJSON_Delete(root);
        return err_response(400, 400, "start_time 格式应为 YYYY-MM-DD HH:MM:SS", out_status);
    }
    time_t t = mktime(&tmv);
    if (t == (time_t)-1 || t < time(NULL)) {
        cJSON_Delete(root);
        return err_response(400, 400, "开始时间不能早于当前时间", out_status);
    }
    int rc = db_plan_update_schedule(id, st_);
    cJSON_Delete(root);
    if (rc != 0) return err_response(500, 500, "调度失败(计划可能正在运行或已终止)", out_status);
    return ok_response(out_status, NULL);
}

/* PUT /api/plans/<id> — 更新计划属性(协调调度用)
 * body: {flight_altitude?, flight_speed?, direction?, heading?}
 * heading: null/缺失=自动计算, 数字=0-359 自定义 */
static struct MHD_Response *h_plan_update(int id, ConnState *st, int *out_status)
{
    cJSON *root = parse_json_body(st, NULL, out_status);
    if (!root) return err_response(400, 400, "JSON 格式错误", out_status);
    int flight_alt = jint(root, "flight_altitude", 0);
    int flight_spd = jint(root, "flight_speed", 0);
    const char *dir = jstr(root, "direction");
    /* heading: 显式 null/缺失 → -1(自动)；数字 → 0-359 */
    int heading = -1;
    cJSON *jh = cJSON_GetObjectItem(root, "heading");
    if (jh && cJSON_IsNumber(jh)) {
        heading = jh->valueint;
        if (heading < 0) heading = 0;
        if (heading > 359) heading = heading % 360;
    }
    if (flight_alt <= 0 || flight_spd <= 0) {
        cJSON_Delete(root);
        return err_response(400, 400, "飞行高度和速度必须大于 0", out_status);
    }
    /* 性能包线校验(与 h_plan_create 一致) */
    int aircraft_id = 0;
    {
        char *pjson = db_plan_get(id);
        if (pjson) {
            cJSON *pj = cJSON_Parse(pjson); free(pjson);
            if (pj) {
                cJSON *ja = cJSON_GetObjectItem(pj, "aircraft_id");
                if (ja) aircraft_id = ja->valueint;
                cJSON_Delete(pj);
            }
        }
    }
    if (aircraft_id > 0) {
        char *env_json = db_aircraft_get_envelope(aircraft_id);
        if (env_json && env_json[0]) {
            char env_msg[256] = {0};
            if (!validate_perf_envelope(env_json, (double)flight_alt, (double)flight_spd,
                                        env_msg, sizeof(env_msg))) {
                free(env_json); cJSON_Delete(root);
                return err_response(400, 400, env_msg, out_status);
            }
        }
        free(env_json);
    }
    int rc = db_plan_update(id, flight_alt, flight_spd, dir, heading);
    cJSON_Delete(root);
    if (rc != 0) return err_response(500, 500, "更新失败(计划可能不存在)", out_status);
    return ok_response(out_status, NULL);
}

/* 取消调度：status 回 'created' */
static struct MHD_Response *h_plan_unschedule(int id, int *out_status)
{
    if (db_plan_unschedule(id) != 0) return err_response(500, 500, "取消调度失败", out_status);
    return ok_response(out_status, NULL);
}

/* ---------- ADSB 报文查询 ---------- */

static struct MHD_Response *h_adsb_list(struct MHD_Connection *conn, int *out_status, int plan_id)
{
    (void)conn;
    const char *limit_s = MHD_lookup_connection_value(conn, MHD_GET_ARGUMENT_KIND, "limit");
    int limit = limit_s ? atoi(limit_s) : 200;
    if (limit <= 0 || limit > 100000) limit = 200;
    char *s = plan_id > 0 ? db_adsb_list(plan_id, limit) : db_adsb_list_recent(limit);
    if (!s) s = strdup("[]");
    cJSON *data = cJSON_Parse(s);
    free(s);
    return ok_response(out_status, data);
}

/* 查询接收的(recv) ADSB 报文 */
static struct MHD_Response *h_adsb_recv_list(struct MHD_Connection *conn, int *out_status)
{
    (void)conn;
    const char *limit_s = MHD_lookup_connection_value(conn, MHD_GET_ARGUMENT_KIND, "limit");
    int limit = limit_s ? atoi(limit_s) : 200;
    if (limit <= 0 || limit > 5000) limit = 200;
    char *s = db_adsb_list_recv_recent(limit);
    if (!s) s = strdup("[]");
    cJSON *data = cJSON_Parse(s);
    free(s);
    return ok_response(out_status, data);
}

/* 查询每个 flight_plan_id 的最新一条报文(用于显示已结束计划的最后位置) */
static struct MHD_Response *h_adsb_latest(struct MHD_Connection *conn, int *out_status)
{
    (void)conn;
    char *s = db_adsb_list_latest();
    if (!s) s = strdup("[]");
    cJSON *data = cJSON_Parse(s);
    free(s);
    return ok_response(out_status, data);
}

/* 手动发送一条 ADSB 报文（direction=send），并广播 */
static struct MHD_Response *h_adsb_send(ConnState *st, int *out_status)
{
    cJSON *root = parse_json_body(st, NULL, out_status);
    if (!root) return err_response(400, 400, "JSON 格式错误", out_status);
    AdsbMessage m = {0};
    m.flight_plan_id = jint(root, "flight_plan_id", 0);
    const char *ic = jstr(root, "icao24");
    if (ic) snprintf(m.icao24, sizeof(m.icao24), "%s", ic);
    const char *cs = jstr(root, "callsign");
    if (cs) snprintf(m.callsign, sizeof(m.callsign), "%s", cs);
    cJSON *j;
    if ((j = cJSON_GetObjectItem(root, "lat")))     m.lat = j->valuedouble;
    if ((j = cJSON_GetObjectItem(root, "lon")))     m.lon = j->valuedouble;
    if ((j = cJSON_GetObjectItem(root, "alt")))     m.alt = j->valuedouble;
    if ((j = cJSON_GetObjectItem(root, "vel")))     m.vel = j->valuedouble;
    if ((j = cJSON_GetObjectItem(root, "heading"))) m.heading = j->valuedouble;
    if ((j = cJSON_GetObjectItem(root, "vrate")))   m.vrate = j->valuedouble;
    if ((j = cJSON_GetObjectItem(root, "ts")) && cJSON_IsNumber(j)) m.ts = j->valuedouble;
    else m.ts = (double)time(NULL);
    cJSON_Delete(root);

    /* CAT21 v2.6 二进制报文: 编码为 hex, 存入 DB, 通过 MQTT 和 WebSocket 广播 */
    char *hex = cat21_to_hex(&m);
    db_adsb_insert(m.flight_plan_id, m.icao24, m.callsign, m.lat, m.lon, m.alt,
                   m.vel, m.heading, m.vrate, m.ts, hex, "send");
    /* 触发 MQTT 与 WebSocket 推送原始 CAT21 二进制报文 */
    mqtt_publish(hex);
    websocket_broadcast(hex);
    free(hex);

    /* 低空预警：高度低于 150m 且非爬升/下降阶段触发
     * (动态高度剖面下起飞爬升/降落下降的低空是正常现象，|vrate|>0.5 时跳过) */
    if (m.alt < 150.0 && fabs(m.vrate) < 0.5) {
        char alert_msg[256];
        snprintf(alert_msg, sizeof(alert_msg),
                 "低空告警: %s(%s) 高度 %.0fm", m.callsign, m.icao24, m.alt);
        db_alert_create(m.flight_plan_id, "low_altitude", "warning",
                        alert_msg, m.lat, m.lon, m.alt, NULL);
        /* 预警也通过 WebSocket 推送 */
        char alert_json[512];
        snprintf(alert_json, sizeof(alert_json),
                 "{\"type\":\"alert\",\"alert_type\":\"low_altitude\","
                 "\"severity\":\"warning\",\"message\":\"%s\","
                 "\"lat\":%.6f,\"lon\":%.6f,\"alt\":%.2f,\"ts\":%.3f}",
                 alert_msg, m.lat, m.lon, m.alt, m.ts);
        websocket_broadcast(alert_json);
    }
    return ok_response(out_status, NULL);
}

/* ---------- 预警 ---------- */

static struct MHD_Response *h_alert_list(struct MHD_Connection *conn, int *out_status)
{
    struct MHD_Response *resp = NULL;
    int uid = require_auth(conn, &resp, out_status);
    if (uid == 0) return resp;
    char *s = db_alert_list(uid);
    if (!s) s = strdup("[]");
    cJSON *data = cJSON_Parse(s);
    free(s);
    return ok_response(out_status, data);
}

/* 当前活跃告警(status=active)，供前端轮询标牌闪烁 */
static struct MHD_Response *h_alert_active(struct MHD_Connection *conn, int *out_status)
{
    struct MHD_Response *resp = NULL;
    int uid = require_auth(conn, &resp, out_status);
    if (uid == 0) return resp;
    char *s = db_alert_list_active();
    if (!s) s = strdup("[]");
    cJSON *data = cJSON_Parse(s);
    free(s);
    return ok_response(out_status, data);
}

/* 仿真告警：关联飞行计划的告警(flight_plan_id IS NOT NULL) */
static struct MHD_Response *h_alert_simulation(struct MHD_Connection *conn, int *out_status)
{
    struct MHD_Response *resp = NULL;
    int uid = require_auth(conn, &resp, out_status);
    if (uid == 0) return resp;
    char *s = db_alert_list_sim(uid);
    if (!s) s = strdup("[]");
    cJSON *data = cJSON_Parse(s);
    free(s);
    return ok_response(out_status, data);
}

/* 仿真预演：创建空域告警(前端检测到入侵时调用) */
static struct MHD_Response *h_alert_sim_create(ConnState *st, struct MHD_Connection *conn, int *out_status)
{
    struct MHD_Response *resp = NULL;
    int uid = require_auth(conn, &resp, out_status);
    if (uid == 0) return resp;
    cJSON *root = parse_json_body(st, &resp, out_status);
    if (!root) return resp;
    int plan_id = jint(root, "flight_plan_id", 0);
    const char *type = jstr(root, "type");
    const char *severity = jstr(root, "severity");
    const char *message = jstr(root, "message");
    if (!type || !severity || !message || plan_id <= 0) {
        cJSON_Delete(root);
        return err_response(400, 400, "flight_plan_id/type/severity/message 不能为空", out_status);
    }
    double lat = jdbl(root, "lat", 0);
    double lon = jdbl(root, "lon", 0);
    double alt = jdbl(root, "alt", 0);
    int new_id = 0;
    int rc = db_alert_create(plan_id, type, severity, message, lat, lon, alt, &new_id);
    cJSON_Delete(root);
    if (rc != 0) return err_response(500, 500, "创建告警失败", out_status);
    cJSON *data = cJSON_CreateObject();
    cJSON_AddNumberToObject(data, "id", new_id);
    return ok_response(out_status, data);
}

/* 仿真预演：恢复空域告警(前端检测到离开时调用) */
static struct MHD_Response *h_alert_sim_resolve(ConnState *st, struct MHD_Connection *conn, int *out_status)
{
    struct MHD_Response *resp = NULL;
    int uid = require_auth(conn, &resp, out_status);
    if (uid == 0) return resp;
    cJSON *root = parse_json_body(st, &resp, out_status);
    if (!root) return resp;
    int plan_id = jint(root, "flight_plan_id", 0);
    const char *type = jstr(root, "type");
    if (plan_id <= 0 || !type) {
        cJSON_Delete(root);
        return err_response(400, 400, "flight_plan_id/type 不能为空", out_status);
    }
    db_alert_resolve(plan_id, type);
    cJSON_Delete(root);
    return ok_response(out_status, NULL);
}

/* ---------- 飞行仿真(计划仿真) ---------- */

/* POST /api/sim/select {plan_ids:[], start_times:{"<pid>":"YYYY-MM-DD HH:MM:SS"}} */
static struct MHD_Response *h_sim_select(ConnState *st, struct MHD_Connection *conn, int *out_status)
{
    struct MHD_Response *resp = NULL;
    int uid = require_auth(conn, &resp, out_status);
    if (uid == 0) return resp;
    cJSON *root = parse_json_body(st, &resp, out_status);
    if (!root) return resp;
    cJSON *ids = cJSON_GetObjectItem(root, "plan_ids");
    cJSON *sts = cJSON_GetObjectItem(root, "start_times");
    if (!ids || !cJSON_IsArray(ids)) {
        cJSON_Delete(root);
        return err_response(400, 400, "plan_ids 数组不能为空", out_status);
    }
    int n = cJSON_GetArraySize(ids);
    if (n > SIM_MAX_PLANS_PER_SESS) {
        cJSON_Delete(root);
        return err_response(400, 400, "参与计划数超上限", out_status);
    }
    SimSelectItem *items = NULL;
    if (n > 0) items = calloc(n, sizeof(SimSelectItem));
    int n_valid = 0;
    for (int i = 0; i < n; i++) {
        cJSON *it = cJSON_GetArrayItem(ids, i);
        if (!it || !cJSON_IsNumber(it)) continue;
        int pid = it->valueint;
        if (pid <= 0) continue;
        items[n_valid].plan_id = pid;
        /* 查 start_times["<pid>"] */
        if (sts && cJSON_IsObject(sts)) {
            char key[32];
            snprintf(key, sizeof(key), "%d", pid);
            cJSON *v = cJSON_GetObjectItem(sts, key);
            if (v && cJSON_IsString(v) && v->valuestring[0]) {
                snprintf(items[n_valid].start_time, sizeof(items[n_valid].start_time),
                         "%s", v->valuestring);
            }
        }
        n_valid++;
    }
    int rc = sim_session_select(uid, items, n_valid);
    free(items);
    cJSON_Delete(root);
    if (rc == -2) return err_response(400, 400, "参与计划数超上限", out_status);
    if (rc != 0)  return err_response(500, 500, "选择计划失败", out_status);
    return ok_response(out_status, NULL);
}

/* POST /api/sim/play {speed?:int} */
static struct MHD_Response *h_sim_play(ConnState *st, struct MHD_Connection *conn, int *out_status)
{
    struct MHD_Response *resp = NULL;
    int uid = require_auth(conn, &resp, out_status);
    if (uid == 0) return resp;
    int speed = 0;
    /* play 可不带 body */
    if (st->body && st->body_len > 0) {
        cJSON *root = parse_json_body(st, NULL, NULL);
        if (root) {
            speed = jint(root, "speed", 0);
            cJSON_Delete(root);
        }
    }
    sim_session_play(uid, speed);
    return ok_response(out_status, NULL);
}

/* POST /api/sim/pause */
static struct MHD_Response *h_sim_pause(struct MHD_Connection *conn, int *out_status)
{
    struct MHD_Response *resp = NULL;
    int uid = require_auth(conn, &resp, out_status);
    if (uid == 0) return resp;
    sim_session_pause(uid);
    return ok_response(out_status, NULL);
}

/* POST /api/sim/reset */
static struct MHD_Response *h_sim_reset(struct MHD_Connection *conn, int *out_status)
{
    struct MHD_Response *resp = NULL;
    int uid = require_auth(conn, &resp, out_status);
    if (uid == 0) return resp;
    sim_session_reset(uid);
    return ok_response(out_status, NULL);
}

/* POST /api/sim/seek {virtual_time:double} */
static struct MHD_Response *h_sim_seek(ConnState *st, struct MHD_Connection *conn, int *out_status)
{
    struct MHD_Response *resp = NULL;
    int uid = require_auth(conn, &resp, out_status);
    if (uid == 0) return resp;
    cJSON *root = parse_json_body(st, &resp, out_status);
    if (!root) return resp;
    cJSON *jvt = cJSON_GetObjectItem(root, "virtual_time");
    if (!jvt || !cJSON_IsNumber(jvt)) {
        cJSON_Delete(root);
        return err_response(400, 400, "virtual_time 不能为空", out_status);
    }
    sim_session_seek(uid, jvt->valuedouble);
    cJSON_Delete(root);
    return ok_response(out_status, NULL);
}

/* POST /api/sim/speed {speed:int} */
static struct MHD_Response *h_sim_speed(ConnState *st, struct MHD_Connection *conn, int *out_status)
{
    struct MHD_Response *resp = NULL;
    int uid = require_auth(conn, &resp, out_status);
    if (uid == 0) return resp;
    cJSON *root = parse_json_body(st, &resp, out_status);
    if (!root) return resp;
    int speed = jint(root, "speed", 4);
    if (speed <= 0) speed = 1;
    sim_session_set_speed(uid, speed);
    cJSON_Delete(root);
    return ok_response(out_status, NULL);
}

/* POST /api/sim/prescan → 同步返回 conflicts */
static struct MHD_Response *h_sim_prescan(struct MHD_Connection *conn, int *out_status)
{
    struct MHD_Response *resp = NULL;
    int uid = require_auth(conn, &resp, out_status);
    if (uid == 0) return resp;
    char *s = sim_session_prescan(uid);
    if (!s) s = strdup("[]");
    cJSON *data = cJSON_Parse(s);
    free(s);
    return ok_response(out_status, data);
}

/* POST /api/sim/clear */
static struct MHD_Response *h_sim_clear(struct MHD_Connection *conn, int *out_status)
{
    struct MHD_Response *resp = NULL;
    int uid = require_auth(conn, &resp, out_status);
    if (uid == 0) return resp;
    sim_session_clear(uid);
    return ok_response(out_status, NULL);
}

/* POST /api/sim/dispatch {plan_id:int, cmd:string, speed?:number, alt?:number, hold_sec?:number, wp_idx?:number}
 * cmd: "speed"|"alt"|"hold"|"direct_wp"|"terminate"|"cancel" */
static struct MHD_Response *h_sim_dispatch(ConnState *st, struct MHD_Connection *conn, int *out_status)
{
    struct MHD_Response *resp = NULL;
    int uid = require_auth(conn, &resp, out_status);
    if (uid == 0) return resp;
    cJSON *root = parse_json_body(st, &resp, out_status);
    if (!root) return resp;

    int plan_id = jint(root, "plan_id", 0);
    const char *cmd_str = jstr(root, "cmd");
    double speed_kmh = jdbl(root, "speed", 0);
    double alt_m     = jdbl(root, "alt", 0);
    double hold_sec  = jdbl(root, "hold_sec", 0);
    int wp_idx       = jint(root, "wp_idx", -1);
    double heading   = jdbl(root, "heading", -1);

    if (plan_id <= 0 || !cmd_str || !cmd_str[0]) {
        cJSON_Delete(root);
        return err_response(400, 400, "plan_id 和 cmd 不能为空", out_status);
    }

    int cmd = -1;
    if      (strcmp(cmd_str, "speed")     == 0) cmd = SIM_DISP_SPEED;
    else if (strcmp(cmd_str, "alt")       == 0) cmd = SIM_DISP_ALT;
    else if (strcmp(cmd_str, "hold")      == 0) cmd = SIM_DISP_HOLD;
    else if (strcmp(cmd_str, "direct_wp") == 0) cmd = SIM_DISP_DIRECT_TO_WP;
    else if (strcmp(cmd_str, "terminate") == 0) cmd = SIM_DISP_TERMINATE;
    else if (strcmp(cmd_str, "cancel")    == 0) cmd = SIM_DISP_CANCEL;
    else if (strcmp(cmd_str, "heading")   == 0) cmd = SIM_DISP_HEADING;

    if (cmd < 0) {
        cJSON_Delete(root);
        return err_response(400, 400, "无效的调度指令", out_status);
    }

    /* 参数校验 */
    if (cmd == SIM_DISP_SPEED && (speed_kmh < 50 || speed_kmh > 2000)) {
        cJSON_Delete(root);
        return err_response(400, 400, "速度范围 50~2000 km/h", out_status);
    }
    if (cmd == SIM_DISP_ALT && (alt_m < 100 || alt_m > 20000)) {
        cJSON_Delete(root);
        return err_response(400, 400, "高度范围 100~20000 m", out_status);
    }
    if (cmd == SIM_DISP_HOLD && hold_sec <= 0) {
        hold_sec = 60;  /* 默认60秒 */
    }
    if (cmd == SIM_DISP_DIRECT_TO_WP && wp_idx < 0) {
        cJSON_Delete(root);
        return err_response(400, 400, "请指定目标航点 wp_idx", out_status);
    }
    if (cmd == SIM_DISP_HEADING && (heading < 0 || heading > 359)) {
        cJSON_Delete(root);
        return err_response(400, 400, "航向范围 0~359 度", out_status);
    }

    int rc = sim_session_dispatch(uid, plan_id, cmd, speed_kmh, alt_m, hold_sec, wp_idx, heading);
    cJSON_Delete(root);

    if (rc == -1) return err_response(404, 404, "仿真会话不存在，请先选择计划", out_status);
    if (rc == -2) return err_response(404, 404, "该计划不在当前仿真会话中", out_status);
    if (rc == -3) return err_response(400, 400, "参数错误或当前时刻无法执行该指令", out_status);
    if (rc != 0)  return err_response(500, 500, "调度失败", out_status);

    return ok_response(out_status, NULL);
}

/* GET /api/sim/state → 主轮询端点 */
static struct MHD_Response *h_sim_state(struct MHD_Connection *conn, int *out_status)
{
    struct MHD_Response *resp = NULL;
    int uid = require_auth(conn, &resp, out_status);
    if (uid == 0) return resp;
    char *s = sim_session_state(uid);
    if (!s) s = strdup("{}");
    cJSON *data = cJSON_Parse(s);
    free(s);
    return ok_response(out_status, data);
}

/* ---------- 路由分发 ---------- */

/* 解析路径中的数字 id：/api/routes/123 -> 123，匹配则返回 1 */
static int parse_id(const char *url, const char *prefix, int *out_id)
{
    size_t plen = strlen(prefix);
    if (strncmp(url, prefix, plen) != 0) return 0;
    if (url[plen] == '\0') { *out_id = 0; return 1; }   /* 列表/创建 */
    if (url[plen] == '/') {
        *out_id = atoi(url + plen + 1);
        return 1;
    }
    return 0;
}

static struct MHD_Response *dispatch(const char *method, const char *url,
                                     struct MHD_Connection *conn,
                                     ConnState *st, int *out_status)
{
    /* OPTIONS 预检 */
    if (strcasecmp(method, "OPTIONS") == 0) {
        *out_status = 204;
        struct MHD_Response *r = MHD_create_response_from_buffer(0, NULL, MHD_RESPMEM_PERSISTENT);
        add_cors_headers(r);
        return r;
    }

    /* 健康检查 */
    if (strcmp(url, "/api/health") == 0 && strcasecmp(method, "GET") == 0) {
        return ok_response(out_status, cJSON_CreateString("ok"));
    }

    /* 用户 */
    if (strcmp(url, "/api/auth/register") == 0 && strcasecmp(method, "POST") == 0)
        return h_register(st, out_status);
    if (strcmp(url, "/api/auth/login") == 0 && strcasecmp(method, "POST") == 0)
        return h_login(st, out_status);
    if (strcmp(url, "/api/auth/profile") == 0 && strcasecmp(method, "GET") == 0)
        return h_profile_get(conn, out_status);
    if (strcmp(url, "/api/auth/profile") == 0 && strcasecmp(method, "PUT") == 0)
        return h_profile_update(st, conn, out_status);

    /* 航线 */
    int id = 0;
    if (parse_id(url, "/api/routes", &id)) {
        if (id == 0) {
            if (strcasecmp(method, "GET") == 0)  return h_route_list(conn, out_status);
            if (strcasecmp(method, "POST") == 0) return h_route_create(st, conn, out_status);
        } else {
            if (strcasecmp(method, "GET") == 0) {
                char *s = db_route_get(id);
                if (!s) return err_response(404, 404, "航线不存在", out_status);
                cJSON *data = cJSON_Parse(s);
                free(s);
                return ok_response(out_status, data);
            }
            if (strcasecmp(method, "PUT") == 0)    return h_route_update(id, st, out_status);
            if (strcasecmp(method, "DELETE") == 0) {
                db_route_delete(id);
                return ok_response(out_status, NULL);
            }
        }
    }

    /* 空域 */
    if (parse_id(url, "/api/airspace", &id)) {
        if (id == 0) {
            if (strcasecmp(method, "GET") == 0)  return h_airspace_list(conn, out_status);
            if (strcasecmp(method, "POST") == 0) return h_airspace_create(st, conn, out_status);
        } else {
            if (strcasecmp(method, "GET") == 0) {
                char *s = db_airspace_get(id);
                if (!s) return err_response(404, 404, "空域不存在", out_status);
                cJSON *data = cJSON_Parse(s);
                free(s);
                return ok_response(out_status, data);
            }
            if (strcasecmp(method, "PUT") == 0)    return h_airspace_update(id, st, out_status);
            if (strcasecmp(method, "DELETE") == 0) {
                db_airspace_delete(id);
                return ok_response(out_status, NULL);
            }
        }
    }

    /* 飞行器 */
    if (parse_id(url, "/api/aircrafts", &id)) {
        if (id == 0) {
            if (strcasecmp(method, "GET") == 0)  return h_aircraft_list(conn, out_status);
            if (strcasecmp(method, "POST") == 0) return h_aircraft_create(st, conn, out_status);
        } else {
            if (strcasecmp(method, "GET") == 0) {
                char *s = db_aircraft_get(id);
                if (!s) return err_response(404, 404, "飞行器不存在", out_status);
                cJSON *data = cJSON_Parse(s);
                free(s);
                return ok_response(out_status, data);
            }
            if (strcasecmp(method, "PUT") == 0)    return h_aircraft_update(id, st, out_status);
            if (strcasecmp(method, "DELETE") == 0) {
                db_aircraft_delete(id);
                return ok_response(out_status, NULL);
            }
        }
    }

    /* 飞行计划 */
    if (parse_id(url, "/api/plans", &id)) {
        if (id == 0) {
            if (strcasecmp(method, "GET") == 0)  return h_plan_list(conn, out_status);
            if (strcasecmp(method, "POST") == 0) return h_plan_create(st, conn, out_status);
        } else {
            /* 子路由优先匹配，避免被下方的 POST→h_plan_start 拦截 */
            /* /api/plans/<id>/terminate */
            if (strstr(url, "/terminate") && strcasecmp(method, "POST") == 0)
                return h_plan_terminate(id, out_status);
            /* /api/plans/<id>/stop */
            if (strstr(url, "/stop") && strcasecmp(method, "POST") == 0)
                return h_plan_stop(id, out_status);
            /* /api/plans/<id>/unschedule — 必须在 /schedule 之前匹配
             * (因 "unschedule" 字符串包含 "schedule"，strstr 会误中) */
            if (strstr(url, "/unschedule") && strcasecmp(method, "POST") == 0)
                return h_plan_unschedule(id, out_status);
            /* /api/plans/<id>/schedule — 写 start_time + status=scheduled */
            if (strstr(url, "/schedule") && strcasecmp(method, "POST") == 0)
                return h_plan_schedule(id, st, out_status);
            if (strcasecmp(method, "GET") == 0) {
                char *s = db_plan_get(id);
                if (!s) return err_response(404, 404, "飞行计划不存在", out_status);
                cJSON *data = cJSON_Parse(s);
                free(s);
                return ok_response(out_status, data);
            }
            if (strcasecmp(method, "PUT") == 0)    return h_plan_update(id, st, out_status);
            if (strcasecmp(method, "POST") == 0)   return h_plan_start(id, out_status);
            if (strcasecmp(method, "DELETE") == 0) {
                db_plan_delete(id);
                return ok_response(out_status, NULL);
            }
        }
    }

    /* ADSB 接收报文(recv) — 必须在 parse_id 之前匹配 */
    if (strcmp(url, "/api/adsb/recv") == 0 && strcasecmp(method, "GET") == 0)
        return h_adsb_recv_list(conn, out_status);

    /* ADSB 每个计划最新报文(已结束计划的最后位置) — 必须在 parse_id 之前匹配 */
    if (strcmp(url, "/api/adsb/latest") == 0 && strcasecmp(method, "GET") == 0)
        return h_adsb_latest(conn, out_status);

    /* ADSB 报文(生成的/send) */
    if (parse_id(url, "/api/adsb", &id)) {
        if (id == 0) {
            if (strcasecmp(method, "GET") == 0)  return h_adsb_list(conn, out_status, 0);
            if (strcasecmp(method, "POST") == 0) return h_adsb_send(st, out_status);
        } else {
            if (strcasecmp(method, "GET") == 0)  return h_adsb_list(conn, out_status, id);
        }
    }

    /* 预警 */
    if (strcmp(url, "/api/alerts") == 0 && strcasecmp(method, "GET") == 0)
        return h_alert_list(conn, out_status);
    if (strcmp(url, "/api/alerts/active") == 0 && strcasecmp(method, "GET") == 0)
        return h_alert_active(conn, out_status);
    if (strcmp(url, "/api/alerts/simulation") == 0 && strcasecmp(method, "GET") == 0)
        return h_alert_simulation(conn, out_status);
    if (strcmp(url, "/api/alerts/sim/create") == 0 && strcasecmp(method, "POST") == 0)
        return h_alert_sim_create(st, conn, out_status);
    if (strcmp(url, "/api/alerts/sim/resolve") == 0 && strcasecmp(method, "POST") == 0)
        return h_alert_sim_resolve(st, conn, out_status);

    /* 飞行仿真(计划仿真) —— 整体迁移到后端的仿真引擎 */
    if (strcmp(url, "/api/sim/select") == 0 && strcasecmp(method, "POST") == 0)
        return h_sim_select(st, conn, out_status);
    if (strcmp(url, "/api/sim/play") == 0 && strcasecmp(method, "POST") == 0)
        return h_sim_play(st, conn, out_status);
    if (strcmp(url, "/api/sim/pause") == 0 && strcasecmp(method, "POST") == 0)
        return h_sim_pause(conn, out_status);
    if (strcmp(url, "/api/sim/reset") == 0 && strcasecmp(method, "POST") == 0)
        return h_sim_reset(conn, out_status);
    if (strcmp(url, "/api/sim/seek") == 0 && strcasecmp(method, "POST") == 0)
        return h_sim_seek(st, conn, out_status);
    if (strcmp(url, "/api/sim/speed") == 0 && strcasecmp(method, "POST") == 0)
        return h_sim_speed(st, conn, out_status);
    if (strcmp(url, "/api/sim/prescan") == 0 && strcasecmp(method, "POST") == 0)
        return h_sim_prescan(conn, out_status);
    if (strcmp(url, "/api/sim/clear") == 0 && strcasecmp(method, "POST") == 0)
        return h_sim_clear(conn, out_status);
    if (strcmp(url, "/api/sim/dispatch") == 0 && strcasecmp(method, "POST") == 0)
        return h_sim_dispatch(st, conn, out_status);
    if (strcmp(url, "/api/sim/state") == 0 && strcasecmp(method, "GET") == 0)
        return h_sim_state(conn, out_status);

    return err_response(404, 404, "接口不存在", out_status);
}

/* ---------- libmicrohttpd 回调 ---------- */

/* 返回类型用 MHD 1.0.1 的 enum MHD_Result（旧版 int 与新头文件回调签名不兼容） */
static enum MHD_Result ahc(void *cls, struct MHD_Connection *conn,
               const char *url, const char *method, const char *version,
               const char *upload_data, size_t *upload_data_size,
               void **con_cls)
{
    (void)cls; (void)version;
    ConnState *st = *con_cls;
    if (!st) {
        st = calloc(1, sizeof(ConnState));
        *con_cls = st;
        return MHD_YES;
    }

    /* 累积请求体 */
    if (*upload_data_size > 0) {
        if (append_body(st, upload_data, *upload_data_size) != 0) {
            *upload_data_size = 0;
            int status = 0;
            struct MHD_Response *r = err_response(413, 413, "请求体过大", &status);
            int rc = MHD_queue_response(conn, status, r);
            MHD_destroy_response(r);
            return rc;
        }
        *upload_data_size = 0;
        return MHD_YES;
    }

    /* 请求体接收完成，开始处理 */
    int status = 200;
    struct MHD_Response *resp = dispatch(method, url, conn, st, &status);
    if (!resp) {
        resp = err_response(500, 500, "内部错误", &status);
    }
    int rc = MHD_queue_response(conn, status, resp);
    MHD_destroy_response(resp);

    /* 释放连接状态 */
    free(st->body);
    free(st);
    *con_cls = NULL;
    return rc;
}

static void request_completed(void *cls, struct MHD_Connection *conn,
                              void **con_cls,
                              enum MHD_RequestTerminationCode toe)
{
    (void)cls; (void)conn; (void)toe;
    ConnState *st = *con_cls;
    if (st) {
        free(st->body);
        free(st);
        *con_cls = NULL;
    }
}

int http_server_start(int port)
{
    /* MHD_USE_INTERNAL_POLLING_THREAD + 线程池：避免单线程模式下慢请求
     * (如 /api/sim/select 加载历史航迹、/api/sim/prescan 冲突预扫描)
     * 阻塞 /api/sim/speed 等快速请求，导致倍数切换不生效 */
    g_daemon = MHD_start_daemon(
        MHD_USE_INTERNAL_POLLING_THREAD | MHD_USE_DEBUG,
        port, NULL, NULL,
        ahc, NULL,
        MHD_OPTION_NOTIFY_COMPLETED, request_completed, NULL,
        MHD_OPTION_CONNECTION_LIMIT, (unsigned int)100,
        MHD_OPTION_THREAD_POOL_SIZE, (unsigned int)8,
        MHD_OPTION_END);
    if (!g_daemon) {
        fprintf(stderr, "[http] MHD_start_daemon 失败 port=%d\n", port);
        return -1;
    }
    printf("[http] REST API 已启动，端口 %d\n", port);
    return 0;
}

void http_server_stop(void)
{
    if (g_daemon) {
        MHD_stop_daemon(g_daemon);
        g_daemon = NULL;
    }
}
