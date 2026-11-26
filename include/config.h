/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 sxzc (xzc@example.com)
 */

#ifndef GENTRACK_CONFIG_H
#define GENTRACK_CONFIG_H

/* 配置参数：从 etc/ 目录下的 *.cfg 文件加载 */

typedef struct {
    char hostaddr[64];
    int  port;
    char dbname[64];
    int  timeout;
    char user[64];
    char pswd[64];
} DbConfig;

typedef struct {
    char host[64];
    int  port;
    char user[64];
    char pswd[64];
    char topic[128];      /* 发布主题(本系统生成的航迹)，默认 gentrack/data */
    char sub_topic[128];  /* 订阅主题(外部ADSB报文)，默认空=不订阅，避免自回环 */
    int  timeout;
} MqttConfig;

typedef struct {
    char host[64];
    int  port;
    int  db;
    int  timeout;
    char pswd[64];
} RedisConfig;

typedef struct {
    DbConfig    db;
    MqttConfig  mqtt;
    RedisConfig redis;
    int  http_port;        /* HTTP REST API 端口，默认 7778 */
    int  ws_port;          /* WebSocket 端口(航迹/告警全局广播)，默认 7779 */
    int  sim_ws_port;      /* 仿真状态 WS 端口(按 user_id 定向推送)，默认 7780 */
    int  track_interval_ms;/* 航迹生成采样间隔，默认 1000ms */
} AppConfig;

/* 从指定目录加载全部配置（etc/），失败返回非 0 */
int  config_load(AppConfig *cfg, const char *dir);

/* 打印配置（脱敏） */
void config_print(const AppConfig *cfg);

#endif /* GENTRACK_CONFIG_H */
