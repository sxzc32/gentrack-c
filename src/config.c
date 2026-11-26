/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 sxzc (xzc@example.com)
 */

/* config.c —— 从 etc/ 目录加载 db/mqtt/redis 配置 */

#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 去除行尾换行与两端空白 */
static void trim(char *s)
{
    char *p = s;
    while (*p == ' ' || *p == '\t') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n > 0 && (s[n-1] == '\n' || s[n-1] == '\r' ||
                     s[n-1] == ' '  || s[n-1] == '\t')) {
        s[--n] = '\0';
    }
}

/* 按 key=val 形式解析单个文件，回填到 out 中对应字段 */
static void parse_kv(const char *key, const char *val, DbConfig *db)
{
    if      (strcmp(key, "hostaddr") == 0) snprintf(db->hostaddr, sizeof(db->hostaddr), "%s", val);
    else if (strcmp(key, "port")     == 0) db->port = atoi(val);
    else if (strcmp(key, "dbname")   == 0) snprintf(db->dbname, sizeof(db->dbname), "%s", val);
    else if (strcmp(key, "timeout")  == 0) db->timeout = atoi(val);
    else if (strcmp(key, "user")     == 0) snprintf(db->user, sizeof(db->user), "%s", val);
    else if (strcmp(key, "pswd")     == 0) snprintf(db->pswd, sizeof(db->pswd), "%s", val);
}

static void parse_kv_mqtt(const char *key, const char *val, MqttConfig *m)
{
    if      (strcmp(key, "host")    == 0) snprintf(m->host, sizeof(m->host), "%s", val);
    else if (strcmp(key, "port")    == 0) m->port = atoi(val);
    else if (strcmp(key, "user")    == 0) snprintf(m->user, sizeof(m->user), "%s", val);
    else if (strcmp(key, "pswd")    == 0) snprintf(m->pswd, sizeof(m->pswd), "%s", val);
    else if (strcmp(key, "topic")   == 0) snprintf(m->topic, sizeof(m->topic), "%s", val);
    else if (strcmp(key, "sub_topic") == 0) snprintf(m->sub_topic, sizeof(m->sub_topic), "%s", val);
    else if (strcmp(key, "timeout") == 0) m->timeout = atoi(val);
}

static void parse_kv_redis(const char *key, const char *val, RedisConfig *r)
{
    if      (strcmp(key, "host")    == 0) snprintf(r->host, sizeof(r->host), "%s", val);
    else if (strcmp(key, "port")    == 0) r->port = atoi(val);
    else if (strcmp(key, "db")      == 0) r->db = atoi(val);
    else if (strcmp(key, "timeout") == 0) r->timeout = atoi(val);
    else if (strcmp(key, "pswd")    == 0) snprintf(r->pswd, sizeof(r->pswd), "%s", val);
}

/* 通用文件解析：把每行 key=val 分发到回调 */
static int load_file(const char *path, void (*cb)(const char *, const char *, void *), void *arg)
{
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    char line[512];
    while (fgets(line, sizeof(line), fp)) {
        /* 跳过注释与空行 */
        char *hash = strchr(line, '#');
        if (hash) *hash = '\0';
        trim(line);
        if (line[0] == '\0') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = line;
        char *val = eq + 1;
        trim(key);
        trim(val);
        if (key[0] && val[0]) cb(key, val, arg);
    }
    fclose(fp);
    return 0;
}

/* 各类型适配回调 */
static void cb_db(const char *k, const char *v, void *arg)    { parse_kv(k, v, (DbConfig *)arg); }
static void cb_mqtt(const char *k, const char *v, void *arg)  { parse_kv_mqtt(k, v, (MqttConfig *)arg); }
static void cb_redis(const char *k, const char *v, void *arg) { parse_kv_redis(k, v, (RedisConfig *)arg); }

int config_load(AppConfig *cfg, const char *dir)
{
    memset(cfg, 0, sizeof(*cfg));
    /* 默认值 */
    cfg->db.port = 5432;
    cfg->db.timeout = 3;
    cfg->mqtt.port = 1883;
    cfg->mqtt.timeout = 30;
    snprintf(cfg->mqtt.topic, sizeof(cfg->mqtt.topic), "gentrack/data");
    cfg->redis.port = 6379;
    cfg->redis.db = 0;
    cfg->redis.timeout = 10;
    cfg->http_port = 7778;
    cfg->ws_port = 7779;
    cfg->sim_ws_port = 7780;
    cfg->track_interval_ms = 1000;

    char path[512];
    int fail = 0;

    snprintf(path, sizeof(path), "%s/db.cfg", dir);
    if (load_file(path, cb_db, &cfg->db) != 0) { fail++; }

    snprintf(path, sizeof(path), "%s/mqtt.cfg", dir);
    if (load_file(path, cb_mqtt, &cfg->mqtt) != 0) { fail++; }

    snprintf(path, sizeof(path), "%s/redis.cfg", dir);
    if (load_file(path, cb_redis, &cfg->redis) != 0) { fail++; }

    return fail == 3 ? -1 : 0;  /* 全部失败才返回错误 */
}

void config_print(const AppConfig *cfg)
{
    printf("[config] DB    %s@%s:%d/%s (timeout=%ds)\n",
           cfg->db.user, cfg->db.hostaddr, cfg->db.port, cfg->db.dbname, cfg->db.timeout);
    printf("[config] MQTT  %s@%s:%d (topic=%s, sub_topic=%s)\n",
           cfg->mqtt.user, cfg->mqtt.host, cfg->mqtt.port, cfg->mqtt.topic,
           cfg->mqtt.sub_topic[0] ? cfg->mqtt.sub_topic : "(无)");
    printf("[config] Redis %s:%d db=%d\n",
           cfg->redis.host, cfg->redis.port, cfg->redis.db);
    printf("[config] HTTP port=%d, WS port=%d, SIM-WS port=%d, track_interval=%dms\n",
           cfg->http_port, cfg->ws_port, cfg->sim_ws_port, cfg->track_interval_ms);
}
