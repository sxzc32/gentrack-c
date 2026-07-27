/* database.c —— PostgreSQL 数据持久化层 */

#define _GNU_SOURCE
#include "database.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <cJSON.h>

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

/* ============================ 空域 ============================ */

int db_airspace_create(const char *name, const char *description, const char *type,
                       const char *polygon_json, const char *start_time,
                       const char *end_time, int user_id, int *out_id)
{
    if (!g_conn) return -1;
    char *e_name = esc(name);
    char *e_desc = esc(description ? description : "");
    const char *type_val = (type && type[0]) ? type : "restricted";
    char *e_type  = esc(type_val);
    char *e_poly = esc(polygon_json);
    char *e_st   = esc(start_time);
    /* end_time 为 NULL 或空串时写 NULL */
    char end_sql[64];
    if (end_time && end_time[0]) {
        char *e_et = esc(end_time);
        snprintf(end_sql, sizeof(end_sql), "'%s'", e_et);
        free(e_et);
    } else {
        snprintf(end_sql, sizeof(end_sql), "NULL");
    }
    char sql[6144];
    snprintf(sql, sizeof(sql),
             "INSERT INTO airspaces(name,description,type,polygon,start_time,end_time,user_id) "
             "VALUES('%s','%s','%s','%s'::json,'%s',%s,%d) RETURNING id",
             e_name, e_desc, e_type, e_poly, e_st, end_sql, user_id);
    free(e_name); free(e_desc); free(e_type); free(e_poly); free(e_st);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int ret = -1;
    if (PQresultStatus(r) == PGRES_TUPLES_OK && PQntuples(r) > 0) {
        if (out_id) *out_id = atoi(PQgetvalue(r, 0, 0));
        ret = 0;
    } else fprintf(stderr, "[db] airspace create: %s\n", PQerrorMessage(g_conn));
    PQclear(r);
    DB_UNLOCK();
    return ret;
}

char *db_airspace_list(int user_id)
{
    if (!g_conn) return NULL;
    char sql[512];
    if (user_id > 0) {
        snprintf(sql, sizeof(sql),
                 "SELECT id,name,description,type,polygon::text,"
                 "to_char(start_time,'YYYY-MM-DD HH24:MI:SS'),"
                 "to_char(end_time,'YYYY-MM-DD HH24:MI:SS'),"
                 "to_char(created_at,'YYYY-MM-DD HH24:MI:SS') "
                 "FROM airspaces WHERE user_id=%d ORDER BY id DESC", user_id);
    } else {
        snprintf(sql, sizeof(sql),
                 "SELECT id,name,description,type,polygon::text,"
                 "to_char(start_time,'YYYY-MM-DD HH24:MI:SS'),"
                 "to_char(end_time,'YYYY-MM-DD HH24:MI:SS'),"
                 "to_char(created_at,'YYYY-MM-DD HH24:MI:SS') "
                 "FROM airspaces ORDER BY id DESC");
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
            const char *type_val = PQgetvalue(r,i,3);
            /* 列序: 0=id 1=name 2=description 3=type 4=polygon
             *       5=start_time 6=end_time 7=created_at */
            int et_null = PQgetisnull(r, i, 6);
            const char *et_val = PQgetvalue(r,i,6);
            char buf[3072];
            int m;
            if (!et_null && et_val && et_val[0]) {
                m = snprintf(buf, sizeof(buf),
                    "%s{\"id\":%s,\"name\":\"%s\",\"description\":\"%s\",\"type\":\"%s\",\"polygon\":%s,"
                    "\"start_time\":\"%s\",\"end_time\":\"%s\",\"created_at\":\"%s\"}",
                    i ? "," : "", PQgetvalue(r,i,0), e_name, e_desc, type_val, PQgetvalue(r,i,4),
                    PQgetvalue(r,i,5), et_val, PQgetvalue(r,i,7));
            } else {
                m = snprintf(buf, sizeof(buf),
                    "%s{\"id\":%s,\"name\":\"%s\",\"description\":\"%s\",\"type\":\"%s\",\"polygon\":%s,"
                    "\"start_time\":\"%s\",\"end_time\":null,\"created_at\":\"%s\"}",
                    i ? "," : "", PQgetvalue(r,i,0), e_name, e_desc, type_val, PQgetvalue(r,i,4),
                    PQgetvalue(r,i,5), PQgetvalue(r,i,7));
            }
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

char *db_airspace_get(int id)
{
    if (!g_conn) return NULL;
    char sql[512];
    snprintf(sql, sizeof(sql),
             "SELECT id,name,description,type,polygon::text,user_id,"
             "to_char(start_time,'YYYY-MM-DD HH24:MI:SS'),"
             "to_char(end_time,'YYYY-MM-DD HH24:MI:SS'),"
             "to_char(created_at,'YYYY-MM-DD HH24:MI:SS') "
             "FROM airspaces WHERE id=%d", id);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    char *out = NULL;
    if (PQresultStatus(r) == PGRES_TUPLES_OK && PQntuples(r) > 0) {
        /* 列序: 0=id 1=name 2=description 3=type 4=polygon 5=user_id
         *       6=start_time 7=end_time 8=created_at */
        int et_null = PQgetisnull(r, 0, 7);
        const char *et_val = PQgetvalue(r,0,7);
        out = malloc(2048);
        if (!et_null && et_val && et_val[0]) {
            snprintf(out, 2048,
                     "{\"id\":%s,\"name\":\"%s\",\"description\":\"%s\",\"type\":\"%s\",\"polygon\":%s,"
                     "\"user_id\":%s,\"start_time\":\"%s\",\"end_time\":\"%s\",\"created_at\":\"%s\"}",
                     PQgetvalue(r,0,0), PQgetvalue(r,0,1), PQgetvalue(r,0,2), PQgetvalue(r,0,3),
                     PQgetvalue(r,0,4), PQgetvalue(r,0,5), PQgetvalue(r,0,6), et_val, PQgetvalue(r,0,8));
        } else {
            snprintf(out, 2048,
                     "{\"id\":%s,\"name\":\"%s\",\"description\":\"%s\",\"type\":\"%s\",\"polygon\":%s,"
                     "\"user_id\":%s,\"start_time\":\"%s\",\"end_time\":null,\"created_at\":\"%s\"}",
                     PQgetvalue(r,0,0), PQgetvalue(r,0,1), PQgetvalue(r,0,2), PQgetvalue(r,0,3),
                     PQgetvalue(r,0,4), PQgetvalue(r,0,5), PQgetvalue(r,0,6), PQgetvalue(r,0,8));
        }
    }
    PQclear(r);
    DB_UNLOCK();
    return out;
}

int db_airspace_update(int id, const char *name, const char *description, const char *type,
                       const char *polygon_json, const char *start_time,
                       const char *end_time)
{
    if (!g_conn) return -1;
    char sets[4096] = {0};
    if (name) {
        char *e = esc(name); snprintf(sets+strlen(sets), sizeof(sets)-strlen(sets), "name='%s',", e); free(e);
    }
    if (description) {
        char *e = esc(description); snprintf(sets+strlen(sets), sizeof(sets)-strlen(sets), "description='%s',", e); free(e);
    }
    if (type) {
        char *e = esc(type); snprintf(sets+strlen(sets), sizeof(sets)-strlen(sets), "type='%s',", e); free(e);
    }
    if (polygon_json) {
        char *e = esc(polygon_json); snprintf(sets+strlen(sets), sizeof(sets)-strlen(sets), "polygon='%s'::json,", e); free(e);
    }
    if (start_time) {
        char *e = esc(start_time); snprintf(sets+strlen(sets), sizeof(sets)-strlen(sets), "start_time='%s',", e); free(e);
    }
    /* end_time: NULL=不更新; 空串=置NULL; 非空=更新 */
    if (end_time) {
        if (end_time[0] == '\0') {
            snprintf(sets+strlen(sets), sizeof(sets)-strlen(sets), "end_time=NULL,");
        } else {
            char *e = esc(end_time); snprintf(sets+strlen(sets), sizeof(sets)-strlen(sets), "end_time='%s',", e); free(e);
        }
    }
    if (strlen(sets) == 0) return 0;
    sets[strlen(sets)-1] = '\0';
    char sql[5120];
    snprintf(sql, sizeof(sql), "UPDATE airspaces SET %s,updated_at=now() WHERE id=%d", sets, id);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int ret = (PQresultStatus(r) == PGRES_COMMAND_OK) ? 0 : -1;
    PQclear(r);
    DB_UNLOCK();
    return ret;
}

int db_airspace_delete(int id)
{
    if (!g_conn) return -1;
    char sql[128];
    snprintf(sql, sizeof(sql), "DELETE FROM airspaces WHERE id=%d", id);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int ret = (PQresultStatus(r) == PGRES_COMMAND_OK) ? 0 : -1;
    PQclear(r);
    DB_UNLOCK();
    return ret;
}

/* 射线法判断点 (lat,lon) 是否在多边形内部 */
static int point_in_polygon(double lat, double lon,
                            const double *plats, const double *plons, int n)
{
    int inside = 0;
    for (int i = 0, j = n - 1; i < n; j = i++) {
        double yi = plats[i], yj = plats[j];
        double xi = plons[i], xj = plons[j];
        if (((yi > lat) != (yj > lat)) &&
            (lon < (xj - xi) * (lat - yi) / (yj - yi) + xi))
            inside = !inside;
    }
    return inside;
}

/* 禁飞区检查：遍历当前生效的 type='prohibited' 空域，检查每个航点是否落入。
 * waypoints_json: "[{lat,lon,alt},...]"
 * 返回: 1=命中禁飞区(out_msg 填充), 0=无冲突, <0=错误 */
int db_airspace_check_prohibited(const char *waypoints_json,
                                 char *out_msg, size_t msg_len)
{
    if (!g_conn || !waypoints_json) return -1;

    cJSON *wps = cJSON_Parse(waypoints_json);
    if (!wps || !cJSON_IsArray(wps)) {
        if (wps) cJSON_Delete(wps);
        return -1;
    }
    int n_wp = cJSON_GetArraySize(wps);
    if (n_wp == 0) { cJSON_Delete(wps); return 0; }

    /* 查询当前生效的禁飞区：start_time<=now 且 (end_time 为空或 >=now) */
    const char *sql =
        "SELECT id,name,polygon::text FROM airspaces "
        "WHERE type='prohibited' AND start_time <= now() "
        "AND (end_time IS NULL OR end_time >= now())";
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int found = 0;
    if (PQresultStatus(r) == PGRES_TUPLES_OK) {
        int n_as = PQntuples(r);
        for (int ai = 0; ai < n_as && !found; ai++) {
            const char *as_id   = PQgetvalue(r, ai, 0);
            const char *as_name = PQgetvalue(r, ai, 1);
            const char *poly_s  = PQgetvalue(r, ai, 2);

            cJSON *poly = cJSON_Parse(poly_s);
            if (!poly || !cJSON_IsArray(poly)) { if (poly) cJSON_Delete(poly); continue; }
            int n_poly = cJSON_GetArraySize(poly);
            if (n_poly < 3) { cJSON_Delete(poly); continue; }

            double *plats = malloc(n_poly * sizeof(double));
            double *plons = malloc(n_poly * sizeof(double));
            if (!plats || !plons) { free(plats); free(plons); cJSON_Delete(poly); continue; }
            for (int k = 0; k < n_poly; k++) {
                cJSON *pt = cJSON_GetArrayItem(poly, k);
                cJSON *jlat = cJSON_GetObjectItem(pt, "lat");
                cJSON *jlon = cJSON_GetObjectItem(pt, "lon");
                plats[k] = jlat ? jlat->valuedouble : 0;
                plons[k] = jlon ? jlon->valuedouble : 0;
            }
            cJSON_Delete(poly);

            /* 逐航点检测 */
            for (int wi = 0; wi < n_wp && !found; wi++) {
                cJSON *wp   = cJSON_GetArrayItem(wps, wi);
                cJSON *jlat = cJSON_GetObjectItem(wp, "lat");
                cJSON *jlon = cJSON_GetObjectItem(wp, "lon");
                double lat = jlat ? jlat->valuedouble : 0;
                double lon = jlon ? jlon->valuedouble : 0;
                if (point_in_polygon(lat, lon, plats, plons, n_poly)) {
                    found = 1;
                    if (out_msg && msg_len > 0)
                        snprintf(out_msg, msg_len,
                                 "航点%d(%.6f,%.6f)落入禁飞区[%s](ID:%s)，禁止飞行",
                                 wi + 1, lat, lon, as_name, as_id);
                }
            }
            free(plats); free(plons);
        }
    }
    PQclear(r);
    DB_UNLOCK();
    cJSON_Delete(wps);
    return found ? 1 : 0;
}

/* 实时空域违规检查：检查单点是否落入当前生效的禁飞区或限飞区。
 * 禁飞区优先：若同时命中禁飞区和限飞区，返回禁飞区。
 * 返回: 0=无冲突, 1=禁飞区, 2=限飞区, <0=错误 */
int db_airspace_check_violation(double lat, double lon,
                                int *out_as_id, char *out_name, size_t name_len)
{
    if (!g_conn) return -1;
    /* 查询当前生效的禁飞区+限飞区（危险区不触发告警） */
    const char *sql =
        "SELECT id,name,type,polygon::text FROM airspaces "
        "WHERE type IN ('prohibited','restricted') "
        "AND start_time <= now() AND (end_time IS NULL OR end_time >= now())";
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int result = 0;  /* 0=无冲突 */
    if (PQresultStatus(r) == PGRES_TUPLES_OK) {
        int n = PQntuples(r);
        int found_prohibited = 0, found_restricted = 0;
        int hit_id = 0;
        char hit_name[128] = {0};
        for (int i = 0; i < n; i++) {
            const char *as_type = PQgetvalue(r, i, 2);
            const char *poly_s  = PQgetvalue(r, i, 3);
            cJSON *poly = cJSON_Parse(poly_s);
            if (!poly || !cJSON_IsArray(poly)) { if (poly) cJSON_Delete(poly); continue; }
            int n_poly = cJSON_GetArraySize(poly);
            if (n_poly < 3) { cJSON_Delete(poly); continue; }

            double *plats = malloc(n_poly * sizeof(double));
            double *plons = malloc(n_poly * sizeof(double));
            if (!plats || !plons) { free(plats); free(plons); cJSON_Delete(poly); continue; }
            for (int k = 0; k < n_poly; k++) {
                cJSON *pt = cJSON_GetArrayItem(poly, k);
                cJSON *jlat = cJSON_GetObjectItem(pt, "lat");
                cJSON *jlon = cJSON_GetObjectItem(pt, "lon");
                plats[k] = jlat ? jlat->valuedouble : 0;
                plons[k] = jlon ? jlon->valuedouble : 0;
            }
            cJSON_Delete(poly);

            if (point_in_polygon(lat, lon, plats, plons, n_poly)) {
                if (strcmp(as_type, "prohibited") == 0) {
                    found_prohibited = 1;
                    hit_id = atoi(PQgetvalue(r, i, 0));
                    snprintf(hit_name, sizeof(hit_name), "%s", PQgetvalue(r, i, 1));
                    free(plats); free(plons);
                    break;  /* 禁飞区优先，立即返回 */
                } else if (!found_restricted) {
                    found_restricted = 1;
                    hit_id = atoi(PQgetvalue(r, i, 0));
                    snprintf(hit_name, sizeof(hit_name), "%s", PQgetvalue(r, i, 1));
                }
            }
            free(plats); free(plons);
        }
        result = found_prohibited ? 1 : (found_restricted ? 2 : 0);
        if (result && out_as_id) *out_as_id = hit_id;
        if (result && out_name && name_len > 0) snprintf(out_name, name_len, "%s", hit_name);
    }
    PQclear(r);
    DB_UNLOCK();
    return result;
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
                   const char *direction, int user_id, int *out_id)
{
    if (!g_conn) return -1;
    char *e_name = esc(name);
    char *e_st   = esc(start_time);
    /* direction: 仅 "reverse" 视为反向，其余(含 NULL/空)一律按 forward */
    const char *dir_val = (direction && strcmp(direction, "reverse") == 0) ? "reverse" : "forward";
    char sql[1024];
    snprintf(sql, sizeof(sql),
             "INSERT INTO flight_plans(name,aircraft_id,route_id,start_time,status,"
             "flight_altitude,flight_speed,direction,user_id) "
             "VALUES('%s',%d,%d,'%s','created',%d,%d,'%s',%d) RETURNING id",
             e_name, aircraft_id, route_id, e_st, flight_altitude, flight_speed, dir_val, user_id);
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

/* 启动 fail-safe：后端重启后内存航迹线程已丢失，DB 里残留的 status='running'
 * 计划既不会被 plan_scheduler 重新触发(只查 scheduled)，也无法生成航迹，
 * 形成"幽灵 running"(显示运行中但无线程/无报文)。启动时统一重置为 'stopped'，
 * 让用户在 Plans.vue 看到真实状态并决定重新启动或终止。返回受影响行数。 */
int db_plan_reset_stale_running(void)
{
    if (!g_conn) return -1;
    const char *sql =
        "UPDATE flight_plans SET status='stopped', updated_at=now() WHERE status='running'";
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int n = -1;
    if (PQresultStatus(r) == PGRES_COMMAND_OK)
        n = atoi(PQcmdTuples(r));
    PQclear(r);
    DB_UNLOCK();
    return n;
}

/* 调度：写 start_time + status='scheduled'，允许从任意非 running 状态重新调度
 * (与"启动"按钮一致，支持 finished/stopped/terminated 计划重跑)。
 * 返回 0=更新成功，-1=计划不存在/正在运行/SQL错误 */
int db_plan_update_schedule(int id, const char *start_time)
{
    if (!g_conn || !start_time) return -1;
    char *e = esc(start_time);
    char sql[256];
    snprintf(sql, sizeof(sql),
             "UPDATE flight_plans SET start_time='%s', status='scheduled', updated_at=now() "
             "WHERE id=%d AND status != 'running'", e, id);
    free(e);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int ret = -1;
    if (PQresultStatus(r) == PGRES_COMMAND_OK) {
        /* 必须检查受影响行数：0 行(计划不存在或正在运行)时 COMMAND_OK 仍为真 */
        ret = (atoi(PQcmdTuples(r)) > 0) ? 0 : -1;
    }
    PQclear(r);
    DB_UNLOCK();
    return ret;
}

/* 取消调度：status 回 'created'，保留 start_time 便于再次调度 */
int db_plan_unschedule(int id)
{
    if (!g_conn) return -1;
    char sql[256];
    snprintf(sql, sizeof(sql),
             "UPDATE flight_plans SET status='created', updated_at=now() "
             "WHERE id=%d AND status='scheduled'", id);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int ret = (PQresultStatus(r) == PGRES_COMMAND_OK) ? 0 : -1;
    PQclear(r);
    DB_UNLOCK();
    return ret;
}

/* 查询所有 status='scheduled' 计划，返回 JSON 数组 [{id, start_epoch}]，caller 释放 */
char *db_plan_list_scheduled(void)
{
    if (!g_conn) return NULL;
    /* start_time 是无时区 TIMESTAMP，存的是本地(Asia/Shanghai)时间串；
     * PostgreSQL 会话时区若为 UTC，extract(epoch from start_time) 会偏 8 小时。
     * 用 AT TIME ZONE 'Asia/Shanghai' 显式声明时间串时区，得到与 time(NULL)(UTC epoch) 一致的值。 */
    const char *sql =
        "SELECT id, extract(epoch from start_time AT TIME ZONE 'Asia/Shanghai') "
        "FROM flight_plans WHERE status='scheduled' ORDER BY id";
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    char *out = NULL;
    if (PQresultStatus(r) == PGRES_TUPLES_OK) {
        int n = PQntuples(r);
        size_t cap = 1024; out = malloc(cap); size_t off = 0;
        off += snprintf(out + off, cap - off, "[");
        for (int i = 0; i < n; i++) {
            char buf[128];
            const char *ids = PQgetvalue(r, i, 0);
            const char *eps = PQgetvalue(r, i, 1);
            int m = snprintf(buf, sizeof(buf), "%s{\"id\":%s,\"start_epoch\":%s}",
                             i ? "," : "", ids, eps);
            while (off + m + 4 > cap) { cap *= 2; out = realloc(out, cap); }
            memcpy(out + off, buf, m); off += m;
        }
        off += snprintf(out + off, cap - off, "]");
    }
    PQclear(r);
    DB_UNLOCK();
    return out;
}

/* 原子抢占：UPDATE status='running' WHERE id=? AND status='scheduled' RETURNING id
 * 防止调度线程多轮询周期内或与手动 h_plan_start 重复触发同一计划 */
int db_plan_claim_scheduled(int id)
{
    if (!g_conn) return -1;
    char sql[256];
    snprintf(sql, sizeof(sql),
             "UPDATE flight_plans SET status='running', updated_at=now() "
             "WHERE id=%d AND status='scheduled' RETURNING id", id);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int claimed = (PQresultStatus(r) == PGRES_TUPLES_OK && PQntuples(r) > 0) ? 1 : 0;
    PQclear(r);
    DB_UNLOCK();
    return claimed;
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
                 "p.flight_altitude,p.flight_speed,p.direction "
                 "FROM flight_plans p WHERE p.user_id=%d ORDER BY p.id DESC", user_id);
    } else {
        snprintf(sql, sizeof(sql),
                 "SELECT p.id,p.name,p.aircraft_id,p.route_id,"
                 "to_char(p.start_time,'YYYY-MM-DD HH24:MI:SS'),"
                 "to_char(p.end_time,'YYYY-MM-DD HH24:MI:SS'),p.status,"
                 "p.flight_altitude,p.flight_speed,p.direction "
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
            const char *dir = PQgetisnull(r,i,9) ? "forward" : PQgetvalue(r,i,9);
            int m = snprintf(buf, sizeof(buf),
                "%s{\"id\":%s,\"name\":\"%s\",\"aircraft_id\":%s,\"route_id\":%s,"
                "\"start_time\":\"%s\",\"end_time\":\"%s\",\"status\":\"%s\","
                "\"flight_altitude\":%s,\"flight_speed\":%s,\"direction\":\"%s\"}",
                i ? "," : "", PQgetvalue(r,i,0), PQgetvalue(r,i,1), PQgetvalue(r,i,2),
                PQgetvalue(r,i,3), PQgetvalue(r,i,4), et, PQgetvalue(r,i,6),
                PQgetvalue(r,i,7), PQgetvalue(r,i,8), dir);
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
             "p.flight_altitude,p.flight_speed,p.direction "
             "FROM flight_plans p WHERE p.id=%d", id);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    char *out = NULL;
    if (PQresultStatus(r) == PGRES_TUPLES_OK && PQntuples(r) > 0) {
        out = malloc(1024);
        const char *et = PQgetisnull(r,0,5) ? "null" : PQgetvalue(r,0,5);
        const char *dir = PQgetisnull(r,0,9) ? "forward" : PQgetvalue(r,0,9);
        snprintf(out, 1024,
                 "{\"id\":%s,\"name\":\"%s\",\"aircraft_id\":%s,\"route_id\":%s,"
                 "\"start_time\":\"%s\",\"end_time\":\"%s\",\"status\":\"%s\","
                 "\"flight_altitude\":%s,\"flight_speed\":%s,\"direction\":\"%s\"}",
                 PQgetvalue(r,0,0), PQgetvalue(r,0,1), PQgetvalue(r,0,2),
                 PQgetvalue(r,0,3), PQgetvalue(r,0,4), et, PQgetvalue(r,0,6),
                 PQgetvalue(r,0,7), PQgetvalue(r,0,8), dir);
    }
    PQclear(r);
    DB_UNLOCK();
    return out;
}

int db_plan_get_detail(int plan_id, char *out_icao24, size_t s1,
                       char *out_callsign, size_t s2,
                       int *out_max_speed, int *out_max_alt,
                       int *out_flight_altitude, int *out_flight_speed,
                       char *out_waypoints, size_t s3,
                       char *out_direction, size_t s4)
{
    if (!g_conn) return -1;
    char sql[512];
    snprintf(sql, sizeof(sql),
             "SELECT a.icao24,a.callsign,a.max_speed,a.max_altitude,"
             "p.flight_altitude,p.flight_speed,r.waypoints::text,p.direction "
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
        if (out_direction) snprintf(out_direction, s4, "%s", PQgetisnull(r,0,7) ? "forward" : PQgetvalue(r,0,7));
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

/* 查询每个 flight_plan_id 的最新一条报文。
 * 用于前端显示已结束(finished/terminated)计划的最后位置——
 * 这些计划的报文可能被运行中计划的高频报文挤出 limit 窗口，
 * 单独按 plan_id 取最新一条可保证其航迹始终可显示。
 * 用 LATERAL JOIN: 对 flight_plans 表每个计划(63行)做一次索引查找+LIMIT 1，
 * 避免 DISTINCT ON 全表扫描(32万行→4ms，提升约500倍)。 */
char *db_adsb_list_latest(void)
{
    if (!g_conn) return NULL;
    const char *sql =
        "SELECT m.id,m.flight_plan_id,m.icao24,m.callsign,m.latitude,m.longitude,m.altitude,"
        "m.velocity,m.heading,m.vertical_rate,m.timestamp,"
        "encode(m.raw_message,'hex'),m.direction,to_char(m.created_at,'YYYY-MM-DD HH24:MI:SS') "
        "FROM flight_plans p "
        "CROSS JOIN LATERAL ("
        "  SELECT id,flight_plan_id,icao24,callsign,latitude,longitude,altitude,velocity,"
        "  heading,vertical_rate,timestamp,raw_message,direction,created_at "
        "  FROM adsb_messages WHERE flight_plan_id = p.id "
        "  ORDER BY timestamp DESC LIMIT 1"
        ") m";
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

int db_alert_resolve_by_id(int alert_id)
{
    if (!g_conn || alert_id <= 0) return -1;
    char sql[256];
    snprintf(sql, sizeof(sql),
             "UPDATE alerts SET status='resolved', resolved_at=now() "
             "WHERE id=%d AND status='active'", alert_id);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int ret = (PQresultStatus(r) == PGRES_COMMAND_OK) ? 0 : -1;
    PQclear(r);
    DB_UNLOCK();
    return ret;
}

/* 将所有仿真活跃告警标记恢复(服务重启兜底)，返回影响行数 */
int db_alert_resolve_all_sim_active(void)
{
    if (!g_conn) return -1;
    const char *sql =
        "UPDATE alerts SET status='resolved', resolved_at=now() "
        "WHERE flight_plan_id IS NOT NULL AND status='active'";
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int n = (PQresultStatus(r) == PGRES_COMMAND_OK) ? atoi(PQcmdTuples(r)) : 0;
    PQclear(r);
    DB_UNLOCK();
    return n;
}

/* 同 db_adsb_list 但 ASC 排序(仿真回放模式用，避免反转10w条) */
char *db_adsb_list_asc(int flight_plan_id, int limit)
{
    if (!g_conn) return NULL;
    char sql[512];
    snprintf(sql, sizeof(sql),
             "SELECT id,icao24,callsign,latitude,longitude,altitude,velocity,heading,"
             "vertical_rate,timestamp,encode(raw_message,'hex'),direction,to_char(created_at,'YYYY-MM-DD HH24:MI:SS') "
             "FROM adsb_messages WHERE flight_plan_id=%d ORDER BY timestamp ASC LIMIT %d",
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

/* 仿真专用: 只查 SimPoint 所需的 6 列(lat/lon/alt/vel/heading/timestamp),
 * 用窗口函数 ROW_NUMBER()+COUNT() OVER() 均匀采样到 limit 条,
 * 跳过 raw_message(每条~200B hex)、icao24、callsign 等大字段,
 * 减少网络传输和 JSON 构建耗时,避免长时间持有全局 DB 互斥锁。 */
char *db_adsb_list_for_sim(int flight_plan_id, int limit)
{
    if (!g_conn || limit <= 0) return NULL;
    char sql[512];
    /* cnt <= limit 时全取(无需采样); 否则按 rn % (cnt/limit) 均匀采样, 首尾各保 1 点 */
    snprintf(sql, sizeof(sql),
        "SELECT latitude,longitude,altitude,velocity,heading,timestamp "
        "FROM ("
        "  SELECT *, ROW_NUMBER() OVER (ORDER BY timestamp) AS rn, COUNT(*) OVER () AS cnt"
        "  FROM adsb_messages WHERE flight_plan_id=%d"
        ") t "
        "WHERE cnt <= %d OR rn=1 OR rn=cnt OR rn %% GREATEST(cnt/%d,1)=0 "
        "ORDER BY timestamp LIMIT %d",
        flight_plan_id, limit, limit, limit + 1);

    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    char *out = NULL;
    if (PQresultStatus(r) == PGRES_TUPLES_OK) {
        int n = PQntuples(r);
        size_t cap = 4096; out = malloc(cap); size_t off = 0;
        off += snprintf(out+off, cap-off, "[");
        for (int i = 0; i < n; i++) {
            char buf[512];
            int m = snprintf(buf, sizeof(buf),
                "%s{\"lat\":%s,\"lon\":%s,\"alt\":%s,\"vel\":%s,\"heading\":%s,\"ts\":%s}",
                i ? "," : "",
                PQgetvalue(r,i,0), PQgetvalue(r,i,1), PQgetvalue(r,i,2),
                PQgetvalue(r,i,3), PQgetvalue(r,i,4), PQgetvalue(r,i,5));
            while (off + m + 4 > cap) { cap *= 2; out = realloc(out, cap); }
            memcpy(out+off, buf, m); off += m;
        }
        off += snprintf(out+off, cap-off, "]");
    }
    PQclear(r);
    DB_UNLOCK();
    return out;
}

/* 仿真专用: 一次性 JOIN 取出构建 SimPlanCtx 所需全部字段 */
int db_plan_get_sim_detail(int plan_id,
                           char *out_name, size_t s_name,
                           int *out_aircraft_id, int *out_route_id,
                           char *out_start_time, size_t s_st,
                           char *out_icao24, size_t s_ic,
                           char *out_callsign, size_t s_cs,
                           char *out_aircraft_category, size_t s_cat,
                           int *out_flight_altitude, int *out_flight_speed,
                           char *out_waypoints, size_t s_wps,
                           char *out_direction, size_t s_dir)
{
    if (!g_conn) return -1;
    char sql[512];
    snprintf(sql, sizeof(sql),
             "SELECT p.name,p.aircraft_id,p.route_id,"
             "to_char(p.start_time,'YYYY-MM-DD HH24:MI:SS'),"
             "a.icao24,a.callsign,a.aircraft_category,"
             "p.flight_altitude,p.flight_speed,r.waypoints::text,p.direction "
             "FROM flight_plans p JOIN aircrafts a ON a.id=p.aircraft_id "
             "LEFT JOIN routes r ON r.id=p.route_id WHERE p.id=%d", plan_id);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    int ret = -1;
    if (PQresultStatus(r) == PGRES_TUPLES_OK && PQntuples(r) > 0) {
        if (out_name)      snprintf(out_name, s_name, "%s", PQgetvalue(r,0,0));
        if (out_aircraft_id) *out_aircraft_id = atoi(PQgetvalue(r,0,1));
        if (out_route_id)    *out_route_id    = atoi(PQgetvalue(r,0,2));
        if (out_start_time)  snprintf(out_start_time, s_st, "%s", PQgetvalue(r,0,3));
        if (out_icao24)      snprintf(out_icao24, s_ic, "%s", PQgetvalue(r,0,4));
        if (out_callsign)    snprintf(out_callsign, s_cs, "%s", PQgetvalue(r,0,5));
        if (out_aircraft_category) snprintf(out_aircraft_category, s_cat, "%s",
                                            PQgetisnull(r,0,6) ? "fixed_wing" : PQgetvalue(r,0,6));
        if (out_flight_altitude) *out_flight_altitude = atoi(PQgetvalue(r,0,7));
        if (out_flight_speed)    *out_flight_speed    = atoi(PQgetvalue(r,0,8));
        if (out_waypoints)   snprintf(out_waypoints, s_wps, "%s", PQgetisnull(r,0,9) ? "[]" : PQgetvalue(r,0,9));
        if (out_direction)   snprintf(out_direction, s_dir, "%s", PQgetisnull(r,0,10) ? "forward" : PQgetvalue(r,0,10));
        ret = 0;
    }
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
    /* 实时预警：flight_plan_id IS NULL（来自 mqtt 真实 ADSB 低空告警等，与飞行计划无关）
     * user_id 参数保留兼容，实时预警与用户无关，全部返回 */
    (void)user_id;
    if (!g_conn) return NULL;
    char sql[512];
    snprintf(sql, sizeof(sql),
             "SELECT a.id,a.flight_plan_id,a.alert_type,a.severity,a.message,"
             "a.latitude,a.longitude,a.altitude,to_char(a.created_at,'YYYY-MM-DD HH24:MI:SS') "
             "FROM alerts a WHERE a.flight_plan_id IS NULL ORDER BY a.id DESC");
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

/* 仿真告警：flight_plan_id IS NOT NULL（来自 track_generator/alerts 监控线程，关联飞行计划）
 * JOIN flight_plans 取计划名称与状态，按 user_id 过滤该用户的计划 */
char *db_alert_list_sim(int user_id)
{
    if (!g_conn) return NULL;
    char sql[768];
    snprintf(sql, sizeof(sql),
             "SELECT a.id,a.flight_plan_id,p.name,a.alert_type,a.severity,a.message,"
             "a.latitude,a.longitude,a.altitude,a.status,"
             "to_char(a.created_at,'YYYY-MM-DD HH24:MI:SS'),"
             "to_char(a.resolved_at,'YYYY-MM-DD HH24:MI:SS') "
             "FROM alerts a JOIN flight_plans p ON p.id=a.flight_plan_id "
             "WHERE p.user_id=%d ORDER BY a.id DESC", user_id);
    DB_LOCK();
    PGresult *r = PQexec(g_conn, sql);
    char *out = NULL;
    if (PQresultStatus(r) == PGRES_TUPLES_OK) {
        int n = PQntuples(r);
        size_t cap = 4096; out = malloc(cap); size_t off = 0;
        off += snprintf(out+off, cap-off, "[");
        for (int i = 0; i < n; i++) {
            /* 列序: 0=id 1=flight_plan_id 2=plan_name 3=alert_type 4=severity
             *       5=message 6=lat 7=lon 8=alt 9=status 10=created_at 11=resolved_at */
            char *e_msg  = esc(PQgetvalue(r,i,5));
            char *e_name = esc(PQgetvalue(r,i,2));
            const char *fp = PQgetisnull(r,i,1) ? "null" : PQgetvalue(r,i,1);
            /* resolved_at: NULL→字面量 null；非 NULL→带引号的时间戳字符串 */
            char ra_val[80];
            if (PQgetisnull(r,i,11)) {
                strcpy(ra_val, "null");
            } else {
                snprintf(ra_val, sizeof(ra_val), "\"%s\"", PQgetvalue(r,i,11));
            }
            char buf[1280];
            int m = snprintf(buf, sizeof(buf),
                "%s{\"id\":%s,\"flight_plan_id\":%s,\"plan_name\":\"%s\",\"type\":\"%s\","
                "\"severity\":\"%s\",\"message\":\"%s\",\"lat\":%s,\"lon\":%s,\"alt\":%s,"
                "\"status\":\"%s\",\"created_at\":\"%s\",\"resolved_at\":%s}",
                i ? "," : "", PQgetvalue(r,i,0), fp, e_name, PQgetvalue(r,i,3),
                PQgetvalue(r,i,4), e_msg, PQgetvalue(r,i,6),
                PQgetvalue(r,i,7), PQgetvalue(r,i,8), PQgetvalue(r,i,9),
                PQgetvalue(r,i,10), ra_val);
            free(e_msg); free(e_name);
            while (off + m + 4 > cap) { cap *= 2; out = realloc(out, cap); }
            memcpy(out+off, buf, m); off += m;
        }
        off += snprintf(out+off, cap-off, "]");
    }
    PQclear(r);
    DB_UNLOCK();
    return out;
}
