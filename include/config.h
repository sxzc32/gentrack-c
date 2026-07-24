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
    char topic[128];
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
    int  ws_port;          /* WebSocket 端口，默认 7779 */
    int  track_interval_ms;/* 航迹生成采样间隔，默认 1000ms */
} AppConfig;

/* 从指定目录加载全部配置（etc/），失败返回非 0 */
int  config_load(AppConfig *cfg, const char *dir);

/* 打印配置（脱敏） */
void config_print(const AppConfig *cfg);

#endif /* GENTRACK_CONFIG_H */
