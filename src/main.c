/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 sxzc (xzc@example.com)
 */

/* main.c —— gentrack-c 程序入口：加载配置、初始化各模块、启动服务、信号处理 */

#include "config.h"
#include "http_server.h"
#include "database.h"
#include "mqtt_client.h"
#include "websocket_server.h"
#include "sim_websocket.h"
#include "track_generator.h"
#include "alerts.h"
#include "plan_scheduler.h"
#include "sim_engine.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <execinfo.h>

static volatile sig_atomic_t g_running = 1;
AppConfig g_config;

static void on_signal(int sig)
{
    /* 异步信号安全：用 write 而非 fprintf */
    char buf[64];
    int n = snprintf(buf, sizeof(buf), "[main] 收到退出信号 %d\n", sig);
    if (n > 0) (void)write(2, buf, (size_t)n);
    g_running = 0;
}

/* 崩溃信号处理：打印信号编号与 backtrace 到 stderr，便于定位"无声崩溃" */
static void crash_handler(int sig)
{
    void *bt[32];
    int n = backtrace(bt, 32);
    fprintf(stderr, "\n[main] *** 进程崩溃! 信号=%d ***\n", sig);
    backtrace_symbols_fd(bt, n, 2);
    fprintf(stderr, "[main] *** backtrace 结束 ***\n");
    fflush(stderr);
    signal(sig, SIG_DFL);
    raise(sig);
}

int main(void)
{
    signal(SIGINT,  on_signal);
    signal(SIGTERM, on_signal);
    /* 忽略 SIGPIPE：写已关闭的 socket(MQTT broker 短暂断开/HTTP 客户端中断)时默认
     * 会终止进程且不留任何日志，表现为后端"无声崩溃"。libmicrohttpd/mosquitto
     * 内部虽多已处理，但保险起见全局忽略，写操作改返回 EPIPE 由调用方判断。 */
    signal(SIGPIPE, SIG_IGN);
    /* 捕获致命信号打印 backtrace，定位崩溃根因（SIGTRAP 不捕获，以免干扰调试器） */
    signal(SIGSEGV, crash_handler);
    signal(SIGABRT, crash_handler);
    signal(SIGBUS,  crash_handler);
    signal(SIGFPE,  crash_handler);
    signal(SIGILL,  crash_handler);
    signal(SIGSYS,  crash_handler);   /* bad system call (seccomp/sandbox) */
    signal(SIGXCPU, crash_handler);   /* CPU 限制超限 */
    signal(SIGXFSZ, crash_handler);   /* 文件大小超限 */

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
        fprintf(stderr, "[main] WebSocket(7779) 启动失败（非致命）\n");
    }

    /* 仿真状态 WS 推送通道（按 user_id 定向，非致命） */
    if (sim_ws_start(g_config.sim_ws_port) != 0) {
        fprintf(stderr, "[main] 仿真 WS(%d) 启动失败（非致命）\n", g_config.sim_ws_port);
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

    /* 计划调度线程：定时触发 status='scheduled' 且到点的飞行计划（非致命） */
    if (plan_scheduler_start() != 0) {
        fprintf(stderr, "[main] 计划调度线程启动失败（非致命）\n");
    }

    /* 仿真引擎线程：飞行仿真逻辑(位置计算/冲突预扫描/空域入侵检测)整体后端化。
     * 启动时调 db_alert_resolve_all_sim_active 清理重启残留的仿真活跃告警。 */
    if (sim_engine_start() != 0) {
        fprintf(stderr, "[main] 仿真引擎线程启动失败（非致命）\n");
    }

    printf("[main] 服务就绪：\n");
    printf("  - HTTP REST : http://0.0.0.0:%d\n", g_config.http_port);
    printf("  - WebSocket : ws://0.0.0.0:%d\n", g_config.ws_port);
    printf("  - Sim WebSocket : ws://0.0.0.0:%d (按 user_id 推送)\n", g_config.sim_ws_port);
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
    printf("  POST   /api/plans/<id>/schedule   调度飞行计划(写start_time,状态=scheduled)\n");
    printf("  POST   /api/plans/<id>/unschedule 取消调度(状态回created)\n");
    printf("  GET    /api/adsb                  最近ADSB报文\n");
    printf("  GET    /api/adsb/<plan_id>        某计划ADSB报文\n");
    printf("  POST   /api/adsb                  手动发送ADSB报文\n");
    printf("  GET    /api/alerts                预警列表\n");
    printf("  GET    /api/alerts/active         活跃告警(标牌闪烁)\n");
    printf("  GET    /api/alerts/simulation     仿真告警列表\n");
    printf("  --- 飞行仿真(计划仿真) ---\n");
    printf("  POST   /api/sim/select            选择参与仿真的计划集\n");
    printf("  POST   /api/sim/play              播放(可选 speed)\n");
    printf("  POST   /api/sim/pause             暂停\n");
    printf("  POST   /api/sim/reset             重置(virtual_time=0)\n");
    printf("  POST   /api/sim/seek              跳转 {virtual_time}\n");
    printf("  POST   /api/sim/speed             调速 {speed}\n");
    printf("  POST   /api/sim/prescan           冲突预扫描(同步返回)\n");
    printf("  POST   /api/sim/clear             销毁会话\n");
    printf("  GET    /api/sim/state             兼容保留(前端已改用 WS 推送)\n");

    while (g_running) {
        sleep(1);
    }

    printf("[main] 收到退出信号，正在关闭...\n");
    http_server_stop();
    sim_engine_stop();      /* 引擎线程先停，停止调用 sim_ws_publish_state */
    alerts_monitor_stop();
    plan_scheduler_stop();
    track_stop_all();
    mqtt_stop();
    websocket_stop();
    sim_ws_stop();          /* 仿真 WS 最后停（在 sim_engine_stop 之后，避免引擎线程访问已销毁的 lws_context） */
    database_close();
    printf("[main] 已退出\n");
    return 0;
}
