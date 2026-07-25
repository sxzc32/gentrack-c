/* main.c —— gentrack-c 程序入口：加载配置、初始化各模块、启动服务、信号处理 */

#include "config.h"
#include "http_server.h"
#include "database.h"
#include "mqtt_client.h"
#include "websocket_server.h"
#include "track_generator.h"
#include "alerts.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static volatile sig_atomic_t g_running = 1;
AppConfig g_config;

static void on_signal(int sig)
{
    (void)sig;
    g_running = 0;
}

int main(void)
{
    signal(SIGINT,  on_signal);
    signal(SIGTERM, on_signal);

    printf("[main] gentrack-c 航迹管理系统后端启动中...\n");

    if (config_load(&g_config, "etc") != 0) {
        fprintf(stderr, "[main] 配置加载失败，使用默认值\n");
    }
    config_print(&g_config);

    if (database_init(&g_config.db) != 0) {
        fprintf(stderr, "[main] 数据库初始化失败，程序退出\n");
        return 1;
    }

    /* WebSocket 推送通道（非致命） */
    if (websocket_start(g_config.ws_port) != 0) {
        fprintf(stderr, "[main] WebSocket 启动失败（非致命）\n");
    }

    /* MQTT 收发（非致命） */
    if (mqtt_init(&g_config.mqtt) != 0) {
        fprintf(stderr, "[main] MQTT 初始化失败（非致命）\n");
    }

    if (http_server_start(g_config.http_port) != 0) {
        fprintf(stderr, "[main] HTTP 服务器启动失败，程序退出\n");
        mqtt_stop();
        websocket_stop();
        database_close();
        return 1;
    }

    /* 告警监控线程：跨航迹间隔检测 + 航迹中断检测（非致命） */
    if (alerts_monitor_start() != 0) {
        fprintf(stderr, "[main] 告警监控线程启动失败（非致命）\n");
    }

    printf("[main] 服务就绪：\n");
    printf("  - HTTP REST : http://0.0.0.0:%d\n", g_config.http_port);
    printf("  - WebSocket : ws://0.0.0.0:%d\n", g_config.ws_port);
    printf("  - MQTT      : %s:%d (topic=%s)\n",
           g_config.mqtt.host, g_config.mqtt.port, g_config.mqtt.topic);
    printf("[main] API 列表:\n");
    printf("  POST   /api/auth/register        用户注册\n");
    printf("  POST   /api/auth/login           用户登录\n");
    printf("  GET    /api/auth/profile          获取当前用户\n");
    printf("  PUT    /api/auth/profile          修改用户信息\n");
    printf("  GET    /api/routes                航线列表\n");
    printf("  POST   /api/routes                创建航线\n");
    printf("  GET    /api/routes/<id>           航线详情\n");
    printf("  PUT    /api/routes/<id>           修改航线\n");
    printf("  DELETE /api/routes/<id>           删除航线\n");
    printf("  GET    /api/aircrafts             飞行器列表\n");
    printf("  POST   /api/aircrafts             创建飞行器\n");
    printf("  GET    /api/aircrafts/<id>        飞行器详情\n");
    printf("  PUT    /api/aircrafts/<id>        修改飞行器\n");
    printf("  DELETE /api/aircrafts/<id>        删除飞行器\n");
    printf("  GET    /api/plans                 飞行计划列表\n");
    printf("  POST   /api/plans                 创建飞行计划\n");
    printf("  GET    /api/plans/<id>            飞行计划详情\n");
    printf("  POST   /api/plans/<id>            启动飞行计划(生成航迹)\n");
    printf("  DELETE /api/plans/<id>            删除飞行计划\n");
    printf("  POST   /api/plans/<id>/terminate  终止飞行计划\n");
    printf("  POST   /api/plans/<id>/stop       停止飞行计划(终止航迹)\n");
    printf("  GET    /api/adsb                  最近ADSB报文\n");
    printf("  GET    /api/adsb/<plan_id>        某计划ADSB报文\n");
    printf("  POST   /api/adsb                  手动发送ADSB报文\n");
    printf("  GET    /api/alerts                预警列表\n");
    printf("  GET    /api/alerts/active         活跃告警(标牌闪烁)\n");

    while (g_running) {
        sleep(1);
    }

    printf("[main] 收到退出信号，正在关闭...\n");
    http_server_stop();
    alerts_monitor_stop();
    track_stop_all();
    mqtt_stop();
    websocket_stop();
    database_close();
    printf("[main] 已退出\n");
    return 0;
}
