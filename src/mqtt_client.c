/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 sxzc (xzc@example.com)
 */

/* mqtt_client.c —— MQTT 收发，接收 ADSB 报文后解析并通过 WebSocket 推送 */

#define _GNU_SOURCE
#include "mqtt_client.h"
#include "adsb_codec.h"
#include "database.h"
#include "alerts.h"
#include "websocket_server.h"

#include <mosquitto.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <pthread.h>

static struct mosquitto *g_mosq = NULL;
static MqttConfig g_cfg;
static int g_connected = 0;

/* 收到消息回调：解析 CAT21 v2.6 二进制(hex)报文，持久化并广播给前端 */
static void on_message(struct mosquitto *m, void *ud, const struct mosquitto_message *msg)
{
    (void)m; (void)ud;
    if (!msg->payload || msg->payloadlen <= 0) return;
    char *text = malloc(msg->payloadlen + 1);
    memcpy(text, msg->payload, msg->payloadlen);
    text[msg->payloadlen] = '\0';

    /* 尝试按 CAT21 v2.6 hex 解析 */
    AdsbMessage am = {0};
    int rc = cat21_from_hex(text, &am);
    if (rc == 0) {
        /* 解析成功：存入 adsb_messages_recv 表（接收报文独立存储）并广播给前端 */
        db_adsb_insert_recv(am.icao24, am.callsign, am.lat, am.lon, am.alt,
                            am.vel, am.heading, am.vrate, am.ts, text);
        websocket_broadcast(text);

        /* 低空告警由 track_generator 的 alert_check_track 负责(带 vrate 爬升/下降判断)，
         * CAT21 v2.6 编码不含 vrate，此处无法区分爬升/下降，故不再重复检查低空，
         * 避免动态高度剖面下起飞/降落阶段产生 flight_plan_id=NULL 的误报。 */
        /* 实时空域入侵检测：禁飞区→critical, 限飞区→warning */
        alert_check_airspace_realtime(am.icao24, am.callsign, am.lat, am.lon, am.alt);
    }
    /* 解析失败则忽略（仅保留 CAT21 v2.6 规范报文） */
    free(text);
}

static void on_connect(struct mosquitto *m, void *ud, int rc)
{
    (void)ud;
    if (rc == 0) {
        g_connected = 1;
        printf("[mqtt] 已连接 %s:%d (发布主题: %s)\n", g_cfg.host, g_cfg.port, g_cfg.topic);
        /* 仅当配置了独立的订阅主题时才订阅，避免订阅自身发布主题导致回环
         * (回环会使 on_message 重复处理自身航迹：重复DB插入+WS广播+空域查询，
         *  6架飞机下DB负载翻倍至24次/秒，远程DB抖动时互斥锁雪崩→航迹7秒+卡顿)。
         * 如需接收外部ADSB报文，在 etc/mqtt.cfg 设置 sub_topic 为外部主题。 */
        if (g_cfg.sub_topic[0] != '\0') {
            mosquitto_subscribe(m, NULL, g_cfg.sub_topic, 0);
            printf("[mqtt] 已订阅外部主题: %s\n", g_cfg.sub_topic);
        } else {
            printf("[mqtt] 未配置 sub_topic，不订阅(避免自回环)\n");
        }
    } else {
        fprintf(stderr, "[mqtt] 连接失败 rc=%d\n", rc);
    }
}

static void on_disconnect(struct mosquitto *m, void *ud, int rc)
{
    (void)m; (void)ud;
    g_connected = 0;
    if (rc) fprintf(stderr, "[mqtt] 意外断开 rc=%d\n", rc);
}

int mqtt_init(const MqttConfig *cfg)
{
    memcpy(&g_cfg, cfg, sizeof(g_cfg));
    mosquitto_lib_init();
    g_mosq = mosquitto_new("gentrack-c", true, NULL);
    if (!g_mosq) {
        fprintf(stderr, "[mqtt] new 失败\n");
        return -1;
    }
    mosquitto_connect_callback_set(g_mosq, on_connect);
    mosquitto_disconnect_callback_set(g_mosq, on_disconnect);
    mosquitto_message_callback_set(g_mosq, on_message);
    if (g_cfg.user[0]) {
        mosquitto_username_pw_set(g_mosq, g_cfg.user, g_cfg.pswd);
    }
    int rc = mosquitto_connect(g_mosq, g_cfg.host, g_cfg.port, g_cfg.timeout);
    if (rc != MOSQ_ERR_SUCCESS) {
        fprintf(stderr, "[mqtt] connect 失败: %s\n", mosquitto_strerror(rc));
        mosquitto_destroy(g_mosq);
        g_mosq = NULL;
        return -1;
    }
    /* 启动网络循环线程（内部自动重连） */
    rc = mosquitto_loop_start(g_mosq);
    if (rc != MOSQ_ERR_SUCCESS) {
        fprintf(stderr, "[mqtt] loop_start 失败: %s\n", mosquitto_strerror(rc));
        return -1;
    }
    return 0;
}

int mqtt_publish(const char *cat21_hex)
{
    if (!g_mosq || !g_connected) return -1;
    return mosquitto_publish(g_mosq, NULL, g_cfg.topic,
                             (int)strlen(cat21_hex), cat21_hex, 0, false);
}

void mqtt_stop(void)
{
    if (g_mosq) {
        mosquitto_loop_stop(g_mosq, true);
        mosquitto_disconnect(g_mosq);
        mosquitto_destroy(g_mosq);
        g_mosq = NULL;
    }
    mosquitto_lib_cleanup();
}
