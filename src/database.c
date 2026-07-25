/* database.c —— PostgreSQL 数据持久化层 */

#define _GNU_SOURCE
#include "database.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

static PGconn *g_conn = NULL;
/* 全局数据库互斥锁：libpq 单连接非线程安全，HTTP 线程与 MQTT/航迹线程需串行访问 */
static pthread_mutex_t g_db_mtx = PTHREAD_MUTEX_INITIALIZER;

/* 转义字符串（不依赖连接，线程安全）：caller 释放 */
static char *esc(const char *s)
{
    if (!s) s = "";
    size_t len = strlen(s);
    char *out = malloc(len * 2 + 1);
    if (!out) return NULL;
    PQescapeString(out, s, len);
    return out;
}

#define DB_LOCK()   pthread_mutex_lock(&g_db_mtx)
#define DB_UNLOCK() pthread_mutex_unlock(&g_db_mtx)

int database_init(const DbConfig *cfg)
{
    char conninfo[512];
    snprintf(conninfo, sizeof(conninfo),
             "hostaddr=%s port=%d dbname=%s user=%s password=%s connect_timeout=%d",
             cfg->hostaddr, cfg->port, cfg->dbname, cfg->user, cfg->pswd, cfg->timeout);
    g_conn = PQconnectdb(conninfo);
    if (!g_conn || PQstatus(g_conn) != CONNECTION_OK) {
        fprintf(stderr, "[db] 连接失败: %s\n", g_conn ? PQerrorMessage(g_conn) : "null");
        if (g_conn) PQfinish(g_conn);
        g_conn = NULL;
        return -1;
    }
    printf("[db] 已连接 %s:%d/%s\n", cfg->hostaddr, cfg->port, cfg->dbname);
    return 0;
}

void database_close(void)
{
    if (g_conn) {
        PQfinish(g_conn);
        g_conn = NULL;
    }
}

PGconn *database_conn(void) { return g_conn; }

/* ============================ 用户 ============================ */

int db_user_register(const char *username, const char *password,
                     const char *display_name, const char *email,
                     const char *phone, int *out_id)
{
    if (!g_conn) return -1;
    char *e_user = esc(username);
    char *e_pwd  = esc(password);
    char *e_dn   = esc(display_name);
    char *e_em   = esc(email);
    char *e_ph   = esc(phone);

    char sql[1024];
    snprintf(sql, sizeof(sql),
             "INSERT INTO users(username,password,display_name,email,phone) "
             "VALUES('%s','%s','%s','%s','%s') RETURNING id",
             e_user, e_pwd, e_dn, e_em, e_ph);
    free(e_user); free(e_pwd); free(e_dn); free(e_em); free(e_ph);

    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int ret = -1;
    if (PQresultStatus(r) == PGRES_TUPLES_OK && PQntuples(r) > 0) {
        if (out_id) *out_id = atoi(PQgetvalue(r, 0, 0));
        ret = 0;
    } else {
        const char *err = PQerrorMessage(g_conn);
        if (strstr(err, "duplicate") || strstr(err, "unique")) ret = -2;
        else fprintf(stderr, "[db] register 失败: %s\n", err);
    }
    PQclear(r);
    DB_UNLOCK();
    return ret;
}

int db_user_login(const char *username, const char *password, int *out_id)
{
    if (!g_conn) return -1;
    char *e_user = esc(username);
    char *e_pwd  = esc(password);
    char sql[512];
    snprintf(sql, sizeof(sql),
             "SELECT id,password FROM users WHERE username='%s'", e_user);
    free(e_user);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int ret = -1;
    if (PQresultStatus(r) != PGRES_TUPLES_OK || PQntuples(r) == 0) {
        ret = -4;  /* 用户不存在 */
    } else {
        const char *db_pwd = PQgetvalue(r, 0, 1);
        if (strcmp(db_pwd, password) == 0) {
            if (out_id) *out_id = atoi(PQgetvalue(r, 0, 0));
            ret = 0;
        } else {
            ret = -3;  /* 密码错误 */
        }
    }
    free(e_pwd);
    PQclear(r);
    DB_UNLOCK();
    return ret;
}

char *db_user_get(int user_id)
{
    if (!g_conn) return NULL;
    char sql[256];
    snprintf(sql, sizeof(sql),
             "SELECT id,username,display_name,email,phone,role,to_char(created_at,'YYYY-MM-DD HH24:MI:SS') "
             "FROM users WHERE id=%d", user_id);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    char *out = NULL;
    if (PQresultStatus(r) == PGRES_TUPLES_OK && PQntuples(r) > 0) {
        out = malloc(512);
        snprintf(out, 512,
                 "{\"id\":%s,\"username\":\"%s\",\"display_name\":\"%s\",\"email\":\"%s\","
                 "\"phone\":\"%s\",\"role\":\"%s\",\"created_at\":\"%s\"}",
                 PQgetvalue(r,0,0), PQgetvalue(r,0,1), PQgetvalue(r,0,2),
                 PQgetvalue(r,0,3), PQgetvalue(r,0,4), PQgetvalue(r,0,5), PQgetvalue(r,0,6));
    }
    PQclear(r);
    DB_UNLOCK();
    return out;
}

int db_user_update(int user_id, const char *display_name,
                   const char *email, const char *phone, const char *new_password)
{
    if (!g_conn) return -1;
    char sql[1024];
    char set_parts[512] = {0};
    if (display_name) {
        char *e = esc(display_name);
        snprintf(set_parts + strlen(set_parts), sizeof(set_parts)-strlen(set_parts),
                 "display_name='%s',", e);
        free(e);
    }
    if (email) {
        char *e = esc(email);
        snprintf(set_parts + strlen(set_parts), sizeof(set_parts)-strlen(set_parts),
                 "email='%s',", e);
        free(e);
    }
    if (phone) {
        char *e = esc(phone);
        snprintf(set_parts + strlen(set_parts), sizeof(set_parts)-strlen(set_parts),
                 "phone='%s',", e);
        free(e);
    }
    if (new_password) {
        char *e = esc(new_password);
        snprintf(set_parts + strlen(set_parts), sizeof(set_parts)-strlen(set_parts),
                 "password='%s',", e);
        free(e);
    }
    if (strlen(set_parts) == 0) return 0;
    set_parts[strlen(set_parts)-1] = '\0';
    snprintf(sql, sizeof(sql), "UPDATE users SET %s,updated_at=now() WHERE id=%d",
             set_parts, user_id);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int ret = (PQresultStatus(r) == PGRES_COMMAND_OK) ? 0 : -1;
    PQclear(r);
    DB_UNLOCK();
    return ret;
}

/* ============================ 航线 ============================ */

int db_route_create(const char *name, const char *description,
                    const char *waypoints_json, int user_id, int *out_id)
{
    if (!g_conn) return -1;
    char *e_name = esc(name);
    char *e_desc = esc(description ? description : "");
    char *e_wp   = esc(waypoints_json);
    char sql[4096];
    snprintf(sql, sizeof(sql),
             "INSERT INTO routes(name,description,waypoints,user_id) "
             "VALUES('%s','%s','%s'::json,%d) RETURNING id",
             e_name, e_desc, e_wp, user_id);
    free(e_name); free(e_desc); free(e_wp);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int ret = -1;
    if (PQresultStatus(r) == PGRES_TUPLES_OK && PQntuples(r) > 0) {
        if (out_id) *out_id = atoi(PQgetvalue(r, 0, 0));
        ret = 0;
    } else fprintf(stderr, "[db] route create: %s\n", PQerrorMessage(g_conn));
    PQclear(r);
    DB_UNLOCK();
    return ret;
}

char *db_route_list(int user_id)
{
    if (!g_conn) return NULL;
    char sql[256];
    if (user_id > 0) {
        snprintf(sql, sizeof(sql),
                 "SELECT id,name,description,waypoints::text,to_char(created_at,'YYYY-MM-DD HH24:MI:SS') "
                 "FROM routes WHERE user_id=%d ORDER BY id DESC", user_id);
    } else {
        snprintf(sql, sizeof(sql),
                 "SELECT id,name,description,waypoints::text,to_char(created_at,'YYYY-MM-DD HH24:MI:SS') "
                 "FROM routes ORDER BY id DESC");
    }
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    char *out = NULL;
    if (PQresultStatus(r) == PGRES_TUPLES_OK) {
        int n = PQntuples(r);
        size_t cap = 4096;
        out = malloc(cap);
        size_t off = 0;
        off += snprintf(out+off, cap-off, "[");
        for (int i = 0; i < n; i++) {
            char *e_name = esc(PQgetvalue(r,i,1));
            char *e_desc = esc(PQgetvalue(r,i,2));
            char buf[2048];
            int m = snprintf(buf, sizeof(buf),
                "%s{\"id\":%s,\"name\":\"%s\",\"description\":\"%s\",\"waypoints\":%s,\"created_at\":\"%s\"}",
                i ? "," : "", PQgetvalue(r,i,0), e_name, e_desc, PQgetvalue(r,i,3), PQgetvalue(r,i,4));
            free(e_name); free(e_desc);
            while (off + m + 4 > cap) { cap *= 2; out = realloc(out, cap); }
            memcpy(out+off, buf, m); off += m;
        }
        off += snprintf(out+off, cap-off, "]");
    }
    PQclear(r);
    DB_UNLOCK();
    return out;
}

char *db_route_get(int id)
{
    if (!g_conn) return NULL;
    char sql[256];
    snprintf(sql, sizeof(sql),
             "SELECT id,name,description,waypoints::text,user_id,to_char(created_at,'YYYY-MM-DD HH24:MI:SS') "
             "FROM routes WHERE id=%d", id);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    char *out = NULL;
    if (PQresultStatus(r) == PGRES_TUPLES_OK && PQntuples(r) > 0) {
        out = malloc(1024);
        snprintf(out, 1024,
                 "{\"id\":%s,\"name\":\"%s\",\"description\":\"%s\",\"waypoints\":%s,"
                 "\"user_id\":%s,\"created_at\":\"%s\"}",
                 PQgetvalue(r,0,0), PQgetvalue(r,0,1), PQgetvalue(r,0,2),
                 PQgetvalue(r,0,3), PQgetvalue(r,0,4), PQgetvalue(r,0,5));
    }
    PQclear(r);
    DB_UNLOCK();
    return out;
}

int db_route_update(int id, const char *name, const char *description,
                    const char *waypoints_json)
{
    if (!g_conn) return -1;
    char sets[2048] = {0};
    if (name) {
        char *e = esc(name); snprintf(sets+strlen(sets), sizeof(sets)-strlen(sets), "name='%s',", e); free(e);
    }
    if (description) {
        char *e = esc(description); snprintf(sets+strlen(sets), sizeof(sets)-strlen(sets), "description='%s',", e); free(e);
    }
    if (waypoints_json) {
        char *e = esc(waypoints_json); snprintf(sets+strlen(sets), sizeof(sets)-strlen(sets), "waypoints='%s'::json,", e); free(e);
    }
    if (strlen(sets) == 0) return 0;
    sets[strlen(sets)-1] = '\0';
    char sql[3072];
    snprintf(sql, sizeof(sql), "UPDATE routes SET %s,updated_at=now() WHERE id=%d", sets, id);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int ret = (PQresultStatus(r) == PGRES_COMMAND_OK) ? 0 : -1;
    PQclear(r);
    DB_UNLOCK();
    return ret;
}

int db_route_delete(int id)
{
    if (!g_conn) return -1;
    char sql[128];
    snprintf(sql, sizeof(sql), "DELETE FROM routes WHERE id=%d", id);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int ret = (PQresultStatus(r) == PGRES_COMMAND_OK) ? 0 : -1;
    PQclear(r);
    DB_UNLOCK();
    return ret;
}

/* ============================ 飞行器 ============================ */

int db_aircraft_create(const char *icao24, const char *callsign,
                       const char *aircraft_type, const char *aircraft_category,
                       const char *registration,
                       int max_altitude, int max_speed, int user_id, int *out_id)
{
    if (!g_conn) return -1;
    char *e_ic = esc(icao24);
    char *e_cs = esc(callsign ? callsign : "");
    char *e_ty = esc(aircraft_type ? aircraft_type : "");
    const char *cat = aircraft_category ? aircraft_category : "fixed_wing";
    char *e_cat = esc(cat);
    char *e_rg = esc(registration ? registration : "");
    char sql[1024];
    snprintf(sql, sizeof(sql),
             "INSERT INTO aircrafts(icao24,callsign,aircraft_type,aircraft_category,registration,max_altitude,max_speed,user_id) "
             "VALUES('%s','%s','%s','%s','%s',%d,%d,%d) RETURNING id",
             e_ic, e_cs, e_ty, e_cat, e_rg, max_altitude, max_speed, user_id);
    free(e_ic); free(e_cs); free(e_ty); free(e_cat); free(e_rg);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int ret = -1;
    if (PQresultStatus(r) == PGRES_TUPLES_OK && PQntuples(r) > 0) {
        if (out_id) *out_id = atoi(PQgetvalue(r, 0, 0));
        ret = 0;
    } else {
        const char *err = PQerrorMessage(g_conn);
        if (strstr(err, "duplicate") || strstr(err, "unique")) ret = -2;
        else fprintf(stderr, "[db] aircraft create: %s\n", err);
    }
    PQclear(r);
    DB_UNLOCK();
    return ret;
}

char *db_aircraft_list(int user_id)
{
    if (!g_conn) return NULL;
    char sql[256];
    if (user_id > 0) {
        snprintf(sql, sizeof(sql),
                 "SELECT id,icao24,callsign,aircraft_type,aircraft_category,registration,max_altitude,max_speed "
                 "FROM aircrafts WHERE user_id=%d ORDER BY id ASC", user_id);
    } else {
        snprintf(sql, sizeof(sql),
                 "SELECT id,icao24,callsign,aircraft_type,aircraft_category,registration,max_altitude,max_speed "
                 "FROM aircrafts ORDER BY id ASC");
    }
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    char *out = NULL;
    if (PQresultStatus(r) == PGRES_TUPLES_OK) {
        int n = PQntuples(r);
        size_t cap = 4096; out = malloc(cap); size_t off = 0;
        off += snprintf(out+off, cap-off, "[");
        for (int i = 0; i < n; i++) {
            char buf[1024];
            int m = snprintf(buf, sizeof(buf),
                "%s{\"id\":%s,\"icao24\":\"%s\",\"callsign\":\"%s\",\"aircraft_type\":\"%s\","
                "\"aircraft_category\":\"%s\",\"registration\":\"%s\",\"max_altitude\":%s,\"max_speed\":%s}",
                i ? "," : "", PQgetvalue(r,i,0), PQgetvalue(r,i,1), PQgetvalue(r,i,2),
                PQgetvalue(r,i,3), PQgetvalue(r,i,4), PQgetvalue(r,i,5), PQgetvalue(r,i,6), PQgetvalue(r,i,7));
            while (off + m + 4 > cap) { cap *= 2; out = realloc(out, cap); }
            memcpy(out+off, buf, m); off += m;
        }
        off += snprintf(out+off, cap-off, "]");
    }
    PQclear(r);
    DB_UNLOCK();
    return out;
}

char *db_aircraft_get(int id)
{
    if (!g_conn) return NULL;
    char sql[256];
    snprintf(sql, sizeof(sql),
             "SELECT id,icao24,callsign,aircraft_type,aircraft_category,registration,max_altitude,max_speed,user_id "
             "FROM aircrafts WHERE id=%d", id);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    char *out = NULL;
    if (PQresultStatus(r) == PGRES_TUPLES_OK && PQntuples(r) > 0) {
        out = malloc(1024);
        snprintf(out, 1024,
                 "{\"id\":%s,\"icao24\":\"%s\",\"callsign\":\"%s\",\"aircraft_type\":\"%s\","
                 "\"aircraft_category\":\"%s\",\"registration\":\"%s\",\"max_altitude\":%s,\"max_speed\":%s,\"user_id\":%s}",
                 PQgetvalue(r,0,0), PQgetvalue(r,0,1), PQgetvalue(r,0,2), PQgetvalue(r,0,3),
                 PQgetvalue(r,0,4), PQgetvalue(r,0,5), PQgetvalue(r,0,6), PQgetvalue(r,0,7), PQgetvalue(r,0,8));
    }
    PQclear(r);
    DB_UNLOCK();
    return out;
}

int db_aircraft_update(int id, const char *callsign, const char *aircraft_type,
                       const char *aircraft_category, const char *registration,
                       int max_altitude, int max_speed)
{
    if (!g_conn) return -1;
    char sets[1024] = {0};
    if (callsign) {
        char *e = esc(callsign); snprintf(sets+strlen(sets), sizeof(sets)-strlen(sets), "callsign='%s',", e); free(e);
    }
    if (aircraft_type) {
        char *e = esc(aircraft_type); snprintf(sets+strlen(sets), sizeof(sets)-strlen(sets), "aircraft_type='%s',", e); free(e);
    }
    if (aircraft_category) {
        char *e = esc(aircraft_category); snprintf(sets+strlen(sets), sizeof(sets)-strlen(sets), "aircraft_category='%s',", e); free(e);
    }
    if (registration) {
        char *e = esc(registration); snprintf(sets+strlen(sets), sizeof(sets)-strlen(sets), "registration='%s',", e); free(e);
    }
    if (max_altitude > 0) snprintf(sets+strlen(sets), sizeof(sets)-strlen(sets), "max_altitude=%d,", max_altitude);
    if (max_speed > 0)    snprintf(sets+strlen(sets), sizeof(sets)-strlen(sets), "max_speed=%d,", max_speed);
    if (strlen(sets) == 0) return 0;
    sets[strlen(sets)-1] = '\0';
    char sql[1536];
    snprintf(sql, sizeof(sql), "UPDATE aircrafts SET %s,updated_at=now() WHERE id=%d", sets, id);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int ret = (PQresultStatus(r) == PGRES_COMMAND_OK) ? 0 : -1;
    PQclear(r);
    DB_UNLOCK();
    return ret;
}

int db_aircraft_delete(int id)
{
    if (!g_conn) return -1;
    char sql[128];
    snprintf(sql, sizeof(sql), "DELETE FROM aircrafts WHERE id=%d", id);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int ret = (PQresultStatus(r) == PGRES_COMMAND_OK) ? 0 : -1;
    PQclear(r);
    DB_UNLOCK();
    return ret;
}

/* ============================ 飞行计划 ============================ */

int db_plan_create(const char *name, int aircraft_id, int route_id,
                   const char *start_time, int flight_altitude, int flight_speed,
                   int user_id, int *out_id)
{
    if (!g_conn) return -1;
    char *e_name = esc(name);
    char *e_st   = esc(start_time);
    char sql[1024];
    snprintf(sql, sizeof(sql),
             "INSERT INTO flight_plans(name,aircraft_id,route_id,start_time,status,"
             "flight_altitude,flight_speed,user_id) "
             "VALUES('%s',%d,%d,'%s','created',%d,%d,%d) RETURNING id",
             e_name, aircraft_id, route_id, e_st, flight_altitude, flight_speed, user_id);
    free(e_name); free(e_st);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int ret = -1;
    if (PQresultStatus(r) == PGRES_TUPLES_OK && PQntuples(r) > 0) {
        if (out_id) *out_id = atoi(PQgetvalue(r, 0, 0));
        ret = 0;
    } else fprintf(stderr, "[db] plan create: %s\n", PQerrorMessage(g_conn));
    PQclear(r);
    DB_UNLOCK();
    return ret;
}

int db_plan_update_status(int id, const char *status)
{
    if (!g_conn) return -1;
    char *e = esc(status);
    char sql[256];
    snprintf(sql, sizeof(sql), "UPDATE flight_plans SET status='%s',updated_at=now() WHERE id=%d",
             e, id);
    free(e);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int ret = (PQresultStatus(r) == PGRES_COMMAND_OK) ? 0 : -1;
    PQclear(r);
    DB_UNLOCK();
    return ret;
}

char *db_plan_list(int user_id)
{
    if (!g_conn) return NULL;
    char sql[512];
    if (user_id > 0) {
        snprintf(sql, sizeof(sql),
                 "SELECT p.id,p.name,p.aircraft_id,p.route_id,"
                 "to_char(p.start_time,'YYYY-MM-DD HH24:MI:SS'),"
                 "to_char(p.end_time,'YYYY-MM-DD HH24:MI:SS'),p.status,"
                 "p.flight_altitude,p.flight_speed "
                 "FROM flight_plans p WHERE p.user_id=%d ORDER BY p.id DESC", user_id);
    } else {
        snprintf(sql, sizeof(sql),
                 "SELECT p.id,p.name,p.aircraft_id,p.route_id,"
                 "to_char(p.start_time,'YYYY-MM-DD HH24:MI:SS'),"
                 "to_char(p.end_time,'YYYY-MM-DD HH24:MI:SS'),p.status,"
                 "p.flight_altitude,p.flight_speed "
                 "FROM flight_plans p ORDER BY p.id DESC");
    }
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    char *out = NULL;
    if (PQresultStatus(r) == PGRES_TUPLES_OK) {
        int n = PQntuples(r);
        size_t cap = 4096; out = malloc(cap); size_t off = 0;
        off += snprintf(out+off, cap-off, "[");
        for (int i = 0; i < n; i++) {
            char buf[1024];
            const char *et = PQgetisnull(r,i,5) ? "null" : PQgetvalue(r,i,5);
            int m = snprintf(buf, sizeof(buf),
                "%s{\"id\":%s,\"name\":\"%s\",\"aircraft_id\":%s,\"route_id\":%s,"
                "\"start_time\":\"%s\",\"end_time\":\"%s\",\"status\":\"%s\","
                "\"flight_altitude\":%s,\"flight_speed\":%s}",
                i ? "," : "", PQgetvalue(r,i,0), PQgetvalue(r,i,1), PQgetvalue(r,i,2),
                PQgetvalue(r,i,3), PQgetvalue(r,i,4), et, PQgetvalue(r,i,6),
                PQgetvalue(r,i,7), PQgetvalue(r,i,8));
            while (off + m + 4 > cap) { cap *= 2; out = realloc(out, cap); }
            memcpy(out+off, buf, m); off += m;
        }
        off += snprintf(out+off, cap-off, "]");
    }
    PQclear(r);
    DB_UNLOCK();
    return out;
}

char *db_plan_get(int id)
{
    if (!g_conn) return NULL;
    char sql[512];
    snprintf(sql, sizeof(sql),
             "SELECT p.id,p.name,p.aircraft_id,p.route_id,"
             "to_char(p.start_time,'YYYY-MM-DD HH24:MI:SS'),"
             "to_char(p.end_time,'YYYY-MM-DD HH24:MI:SS'),p.status,"
             "p.flight_altitude,p.flight_speed "
             "FROM flight_plans p WHERE p.id=%d", id);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    char *out = NULL;
    if (PQresultStatus(r) == PGRES_TUPLES_OK && PQntuples(r) > 0) {
        out = malloc(1024);
        const char *et = PQgetisnull(r,0,5) ? "null" : PQgetvalue(r,0,5);
        snprintf(out, 1024,
                 "{\"id\":%s,\"name\":\"%s\",\"aircraft_id\":%s,\"route_id\":%s,"
                 "\"start_time\":\"%s\",\"end_time\":\"%s\",\"status\":\"%s\","
                 "\"flight_altitude\":%s,\"flight_speed\":%s}",
                 PQgetvalue(r,0,0), PQgetvalue(r,0,1), PQgetvalue(r,0,2),
                 PQgetvalue(r,0,3), PQgetvalue(r,0,4), et, PQgetvalue(r,0,6),
                 PQgetvalue(r,0,7), PQgetvalue(r,0,8));
    }
    PQclear(r);
    DB_UNLOCK();
    return out;
}

int db_plan_get_detail(int plan_id, char *out_icao24, size_t s1,
                       char *out_callsign, size_t s2,
                       int *out_max_speed, int *out_max_alt,
                       int *out_flight_altitude, int *out_flight_speed,
                       char *out_waypoints, size_t s3)
{
    if (!g_conn) return -1;
    char sql[512];
    snprintf(sql, sizeof(sql),
             "SELECT a.icao24,a.callsign,a.max_speed,a.max_altitude,"
             "p.flight_altitude,p.flight_speed,r.waypoints::text "
             "FROM flight_plans p JOIN aircrafts a ON a.id=p.aircraft_id "
             "LEFT JOIN routes r ON r.id=p.route_id WHERE p.id=%d", plan_id);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int ret = -1;
    if (PQresultStatus(r) == PGRES_TUPLES_OK && PQntuples(r) > 0) {
        if (out_icao24)   snprintf(out_icao24, s1, "%s", PQgetvalue(r,0,0));
        if (out_callsign) snprintf(out_callsign, s2, "%s", PQgetvalue(r,0,1));
        if (out_max_speed) *out_max_speed = atoi(PQgetvalue(r,0,2));
        if (out_max_alt)   *out_max_alt   = atoi(PQgetvalue(r,0,3));
        if (out_flight_altitude) *out_flight_altitude = atoi(PQgetvalue(r,0,4));
        if (out_flight_speed)    *out_flight_speed    = atoi(PQgetvalue(r,0,5));
        if (out_waypoints) snprintf(out_waypoints, s3, "%s", PQgetisnull(r,0,6) ? "[]" : PQgetvalue(r,0,6));
        ret = 0;
    }
    PQclear(r);
    DB_UNLOCK();
    return ret;
}

int db_plan_delete(int id)
{
    if (!g_conn) return -1;
    char sql[128];
    snprintf(sql, sizeof(sql), "DELETE FROM flight_plans WHERE id=%d", id);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int ret = (PQresultStatus(r) == PGRES_COMMAND_OK) ? 0 : -1;
    PQclear(r);
    DB_UNLOCK();
    return ret;
}

/* ============================ ADSB 报文 ============================ */

int db_adsb_insert(int flight_plan_id, const char *icao24, const char *callsign,
                   double lat, double lon, double alt, double vel,
                   double heading, double vrate, double ts,
                   const char *raw, const char *direction)
{
    if (!g_conn) return -1;
    char *e_ic = esc(icao24);
    char *e_cs = esc(callsign ? callsign : "");
    char *e_raw = esc(raw ? raw : "");
    char *e_dir = esc(direction ? direction : "send");
    char idbuf[32];
    if (flight_plan_id > 0) snprintf(idbuf, sizeof(idbuf), "%d", flight_plan_id);
    else                    snprintf(idbuf, sizeof(idbuf), "NULL");
    char sql[1024];
    snprintf(sql, sizeof(sql),
             "INSERT INTO adsb_messages(flight_plan_id,icao24,callsign,latitude,longitude,"
             "altitude,velocity,heading,vertical_rate,timestamp,raw_message,direction) "
             "VALUES(%s,'%s','%s',%.6f,%.6f,%.2f,%.2f,%.2f,%.2f,%.3f,decode('%s','hex'),'%s')",
             idbuf, e_ic, e_cs,
             lat, lon, alt, vel, heading, vrate, ts, e_raw, e_dir);
    free(e_ic); free(e_cs); free(e_raw); free(e_dir);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int ret = (PQresultStatus(r) == PGRES_COMMAND_OK) ? 0 : -1;
    if (ret != 0) fprintf(stderr, "[db] adsb insert: %s\n", PQerrorMessage(g_conn));
    PQclear(r);
    DB_UNLOCK();
    return ret;
}

/* 插入接收的(recv) ADSB 报文到 adsb_messages_recv 表 */
int db_adsb_insert_recv(const char *icao24, const char *callsign,
                        double lat, double lon, double alt, double vel,
                        double heading, double vrate, double ts,
                        const char *raw)
{
    if (!g_conn) return -1;
    char *e_ic = esc(icao24);
    char *e_cs = esc(callsign ? callsign : "");
    char *e_raw = esc(raw ? raw : "");
    char sql[1024];
    snprintf(sql, sizeof(sql),
             "INSERT INTO adsb_messages_recv(icao24,callsign,latitude,longitude,"
             "altitude,velocity,heading,vertical_rate,timestamp,raw_message) "
             "VALUES('%s','%s',%.6f,%.6f,%.2f,%.2f,%.2f,%.2f,%.3f,decode('%s','hex'))",
             e_ic, e_cs,
             lat, lon, alt, vel, heading, vrate, ts, e_raw);
    free(e_ic); free(e_cs); free(e_raw);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int ret = (PQresultStatus(r) == PGRES_COMMAND_OK) ? 0 : -1;
    if (ret != 0) fprintf(stderr, "[db] adsb recv insert: %s\n", PQerrorMessage(g_conn));
    PQclear(r);
    DB_UNLOCK();
    return ret;
}

char *db_adsb_list(int flight_plan_id, int limit)
{
    if (!g_conn) return NULL;
    char sql[512];
    snprintf(sql, sizeof(sql),
             "SELECT id,icao24,callsign,latitude,longitude,altitude,velocity,heading,"
             "vertical_rate,timestamp,encode(raw_message,'hex'),direction,to_char(created_at,'YYYY-MM-DD HH24:MI:SS') "
             "FROM adsb_messages WHERE flight_plan_id=%d ORDER BY timestamp DESC LIMIT %d",
             flight_plan_id, limit);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    char *out = NULL;
    if (PQresultStatus(r) == PGRES_TUPLES_OK) {
        int n = PQntuples(r);
        size_t cap = 8192; out = malloc(cap); size_t off = 0;
        off += snprintf(out+off, cap-off, "[");
        for (int i = 0; i < n; i++) {
            char *e_raw = esc(PQgetvalue(r,i,10));
            char buf[1024];
            int m = snprintf(buf, sizeof(buf),
                "%s{\"id\":%s,\"icao24\":\"%s\",\"callsign\":\"%s\",\"lat\":%s,\"lon\":%s,"
                "\"alt\":%s,\"vel\":%s,\"heading\":%s,\"vrate\":%s,\"ts\":%s,"
                "\"raw_message\":\"%s\",\"direction\":\"%s\",\"created_at\":\"%s\"}",
                i ? "," : "", PQgetvalue(r,i,0), PQgetvalue(r,i,1), PQgetvalue(r,i,2),
                PQgetvalue(r,i,3), PQgetvalue(r,i,4), PQgetvalue(r,i,5), PQgetvalue(r,i,6),
                PQgetvalue(r,i,7), PQgetvalue(r,i,8), PQgetvalue(r,i,9),
                e_raw, PQgetvalue(r,i,11), PQgetvalue(r,i,12));
            free(e_raw);
            while (off + m + 4 > cap) { cap *= 2; out = realloc(out, cap); }
            memcpy(out+off, buf, m); off += m;
        }
        off += snprintf(out+off, cap-off, "]");
    }
    PQclear(r);
    DB_UNLOCK();
    return out;
}

char *db_adsb_list_recent(int limit)
{
    if (!g_conn) return NULL;
    char sql[512];
    snprintf(sql, sizeof(sql),
             "SELECT id,flight_plan_id,icao24,callsign,latitude,longitude,altitude,velocity,heading,"
             "vertical_rate,timestamp,encode(raw_message,'hex'),direction,to_char(created_at,'YYYY-MM-DD HH24:MI:SS') "
             "FROM adsb_messages ORDER BY timestamp DESC LIMIT %d", limit);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    char *out = NULL;
    if (PQresultStatus(r) == PGRES_TUPLES_OK) {
        int n = PQntuples(r);
        size_t cap = 8192; out = malloc(cap); size_t off = 0;
        off += snprintf(out+off, cap-off, "[");
        for (int i = 0; i < n; i++) {
            char *e_raw = esc(PQgetvalue(r,i,11));
            const char *pid = PQgetisnull(r,i,1) ? "0" : PQgetvalue(r,i,1);
            char buf[1024];
            int m = snprintf(buf, sizeof(buf),
                "%s{\"id\":%s,\"plan_id\":%s,\"icao24\":\"%s\",\"callsign\":\"%s\",\"lat\":%s,\"lon\":%s,"
                "\"alt\":%s,\"vel\":%s,\"heading\":%s,\"vrate\":%s,\"ts\":%s,"
                "\"raw_message\":\"%s\",\"direction\":\"%s\",\"created_at\":\"%s\"}",
                i ? "," : "", PQgetvalue(r,i,0), pid, PQgetvalue(r,i,2), PQgetvalue(r,i,3),
                PQgetvalue(r,i,4), PQgetvalue(r,i,5), PQgetvalue(r,i,6), PQgetvalue(r,i,7),
                PQgetvalue(r,i,8), PQgetvalue(r,i,9), PQgetvalue(r,i,10),
                e_raw, PQgetvalue(r,i,12), PQgetvalue(r,i,13));
            free(e_raw);
            while (off + m + 4 > cap) { cap *= 2; out = realloc(out, cap); }
            memcpy(out+off, buf, m); off += m;
        }
        off += snprintf(out+off, cap-off, "]");
    }
    PQclear(r);
    DB_UNLOCK();
    return out;
}

/* 查询接收的(recv)最近报文 */
char *db_adsb_list_recv_recent(int limit)
{
    if (!g_conn) return NULL;
    char sql[512];
    snprintf(sql, sizeof(sql),
             "SELECT id,icao24,callsign,latitude,longitude,altitude,velocity,heading,"
             "vertical_rate,timestamp,encode(raw_message,'hex'),to_char(created_at,'YYYY-MM-DD HH24:MI:SS') "
             "FROM adsb_messages_recv ORDER BY timestamp DESC LIMIT %d", limit);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    char *out = NULL;
    if (PQresultStatus(r) == PGRES_TUPLES_OK) {
        int n = PQntuples(r);
        size_t cap = 8192; out = malloc(cap); size_t off = 0;
        off += snprintf(out+off, cap-off, "[");
        for (int i = 0; i < n; i++) {
            char *e_raw = esc(PQgetvalue(r,i,10));
            char buf[1024];
            int m = snprintf(buf, sizeof(buf),
                "%s{\"id\":%s,\"icao24\":\"%s\",\"callsign\":\"%s\",\"lat\":%s,\"lon\":%s,"
                "\"alt\":%s,\"vel\":%s,\"heading\":%s,\"vrate\":%s,\"ts\":%s,"
                "\"raw_message\":\"%s\",\"direction\":\"recv\",\"created_at\":\"%s\"}",
                i ? "," : "", PQgetvalue(r,i,0), PQgetvalue(r,i,1), PQgetvalue(r,i,2),
                PQgetvalue(r,i,3), PQgetvalue(r,i,4), PQgetvalue(r,i,5), PQgetvalue(r,i,6),
                PQgetvalue(r,i,7), PQgetvalue(r,i,8), PQgetvalue(r,i,9),
                e_raw, PQgetvalue(r,i,11));
            free(e_raw);
            while (off + m + 4 > cap) { cap *= 2; out = realloc(out, cap); }
            memcpy(out+off, buf, m); off += m;
        }
        off += snprintf(out+off, cap-off, "]");
    }
    PQclear(r);
    DB_UNLOCK();
    return out;
}

/* ============================ 预警 ============================ */

int db_alert_create(int flight_plan_id, const char *type, const char *severity,
                    const char *message, double lat, double lon, double alt, int *out_id)
{
    if (!g_conn) return -1;
    char *e_type = esc(type);
    char *e_sev  = esc(severity ? severity : "warning");
    char *e_msg  = esc(message);
    char idbuf[32];
    if (flight_plan_id > 0) snprintf(idbuf, sizeof(idbuf), "%d", flight_plan_id);
    else                    snprintf(idbuf, sizeof(idbuf), "NULL");
    char sql[1024];
    snprintf(sql, sizeof(sql),
             "INSERT INTO alerts(flight_plan_id,alert_type,severity,message,latitude,longitude,altitude,status) "
             "VALUES(%s,'%s','%s','%s',%.6f,%.6f,%.2f,'active') RETURNING id",
             idbuf, e_type, e_sev, e_msg, lat, lon, alt);
    free(e_type); free(e_sev); free(e_msg);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int ret = -1;
    if (PQresultStatus(r) == PGRES_TUPLES_OK && PQntuples(r) > 0) {
        if (out_id) *out_id = atoi(PQgetvalue(r, 0, 0));
        ret = 0;
    } else {
        if (PQresultStatus(r) == PGRES_COMMAND_OK) ret = 0;  /* 无 RETURNING 也算成功 */
        else fprintf(stderr, "[db] alert create: %s\n", PQerrorMessage(g_conn));
    }
    PQclear(r);
    DB_UNLOCK();
    return ret;
}

int db_alert_resolve(int flight_plan_id, const char *type)
{
    if (!g_conn) return -1;
    char *e_type = esc(type);
    char sql[512];
    snprintf(sql, sizeof(sql),
             "UPDATE alerts SET status='resolved', resolved_at=now() "
             "WHERE flight_plan_id=%d AND alert_type='%s' AND status='active'",
             flight_plan_id, e_type);
    free(e_type);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int ret = (PQresultStatus(r) == PGRES_COMMAND_OK) ? 0 : -1;
    PQclear(r);
    DB_UNLOCK();
    return ret;
}

char *db_alert_list_active(void)
{
    if (!g_conn) return NULL;
    char sql[512];
    snprintf(sql, sizeof(sql),
             "SELECT id,flight_plan_id,alert_type,severity,message,latitude,longitude,altitude "
             "FROM alerts WHERE status='active' ORDER BY id DESC");
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    char *out = NULL;
    if (PQresultStatus(r) == PGRES_TUPLES_OK) {
        int n = PQntuples(r);
        size_t cap = 4096; out = malloc(cap); size_t off = 0;
        off += snprintf(out+off, cap-off, "[");
        for (int i = 0; i < n; i++) {
            char *e_msg = esc(PQgetvalue(r,i,4));
            const char *fp = PQgetisnull(r,i,1) ? "null" : PQgetvalue(r,i,1);
            char buf[1024];
            int m = snprintf(buf, sizeof(buf),
                "%s{\"id\":%s,\"flight_plan_id\":%s,\"type\":\"%s\",\"severity\":\"%s\","
                "\"message\":\"%s\",\"lat\":%s,\"lon\":%s,\"alt\":%s}",
                i ? "," : "", PQgetvalue(r,i,0), fp, PQgetvalue(r,i,2),
                PQgetvalue(r,i,3), e_msg, PQgetvalue(r,i,5), PQgetvalue(r,i,6),
                PQgetvalue(r,i,7));
            free(e_msg);
            while (off + m + 4 > cap) { cap *= 2; out = realloc(out, cap); }
            memcpy(out+off, buf, m); off += m;
        }
        off += snprintf(out+off, cap-off, "]");
    }
    PQclear(r);
    DB_UNLOCK();
    return out;
}

char *db_alert_list(int user_id)
{
    if (!g_conn) return NULL;
    char sql[512];
    snprintf(sql, sizeof(sql),
             "SELECT a.id,a.flight_plan_id,a.alert_type,a.severity,a.message,"
             "a.latitude,a.longitude,a.altitude,to_char(a.created_at,'YYYY-MM-DD HH24:MI:SS') "
             "FROM alerts a LEFT JOIN flight_plans p ON p.id=a.flight_plan_id "
             "WHERE p.user_id=%d OR a.flight_plan_id IS NULL ORDER BY a.id DESC", user_id);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    char *out = NULL;
    if (PQresultStatus(r) == PGRES_TUPLES_OK) {
        int n = PQntuples(r);
        size_t cap = 4096; out = malloc(cap); size_t off = 0;
        off += snprintf(out+off, cap-off, "[");
        for (int i = 0; i < n; i++) {
            char *e_msg = esc(PQgetvalue(r,i,4));
            const char *fp = PQgetisnull(r,i,1) ? "null" : PQgetvalue(r,i,1);
            char buf[1024];
            int m = snprintf(buf, sizeof(buf),
                "%s{\"id\":%s,\"flight_plan_id\":%s,\"type\":\"%s\",\"severity\":\"%s\","
                "\"message\":\"%s\",\"lat\":%s,\"lon\":%s,\"alt\":%s,\"created_at\":\"%s\"}",
                i ? "," : "", PQgetvalue(r,i,0), fp, PQgetvalue(r,i,2),
                PQgetvalue(r,i,3), e_msg, PQgetvalue(r,i,5), PQgetvalue(r,i,6),
                PQgetvalue(r,i,7), PQgetvalue(r,i,8));
            free(e_msg);
            while (off + m + 4 > cap) { cap *= 2; out = realloc(out, cap); }
            memcpy(out+off, buf, m); off += m;
        }
        off += snprintf(out+off, cap-off, "]");
    }
    PQclear(r);
    DB_UNLOCK();
    return out;
}
