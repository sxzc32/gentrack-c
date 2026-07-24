/* mqtt_client.c —— MQTT 收发，接收 ADSB 报文后解析并通过 WebSocket 推送 */

#define _GNU_SOURCE
#include "mqtt_client.h"
#include "adsb_codec.h"
#include "database.h"
#include "websocket_server.h"

#include <mosquitto.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

static struct mosquitto *g_mosq = NULL;
static MqttConfig g_cfg;
static int g_connected = 0;

/* 收到消息回调：解析 ADSB 报文，持久化并广播给前端 */
static void on_message(struct mosquitto *m, void *ud, const struct mosquitto_message *msg)
{
    (void)m; (void)ud;
    if (!msg->payload || msg->payloadlen <= 0) return;
    char *text = malloc(msg->payloadlen + 1);
    memcpy(text, msg->payload, msg->payloadlen);
    text[msg->payloadlen] = '\0';

    AdsbMessage am = {0};
    int rc = adsb_from_asterix(text, &am);
    if (rc == 0) {
        /* 解析成功：持久化（direction=recv）并推送给前端 */
        char *json = adsb_encode(&am);
        db_adsb_insert(0, am.icao24, am.callsign, am.lat, am.lon, am.alt,
                       am.vel, am.heading, am.vrate, am.ts, text, "recv");
        websocket_broadcast(json);
        free(json);

        /* 简单预警：高度低于 150m 视为低空告警 */
        if (am.alt < 150.0) {
            char alert_msg[256];
            snprintf(alert_msg, sizeof(alert_msg),
                     "低空告警: %s(%s) 高度 %.0fm", am.callsign, am.icao24, am.alt);
            db_alert_create(0, "low_altitude", "warning", alert_msg,
                            am.lat, am.lon, am.alt);
        }
    } else {
        /* 非标准 Asterix，尝试当 JSON 解析 */
        AdsbMessage am2 = {0};
        if (adsb_decode(text, &am2) == 0) {
            char *json = adsb_encode(&am2);
            db_adsb_insert(0, am2.icao24, am2.callsign, am2.lat, am2.lon, am2.alt,
                           am2.vel, am2.heading, am2.vrate, am2.ts, text, "recv");
            websocket_broadcast(json);
            free(json);
        }
    }
    free(text);
}

static void on_connect(struct mosquitto *m, void *ud, int rc)
{
    (void)ud;
    if (rc == 0) {
        g_connected = 1;
        printf("[mqtt] 已连接 %s:%d\n", g_cfg.host, g_cfg.port);
        mosquitto_subscribe(m, NULL, g_cfg.topic, 0);
        printf("[mqtt] 已订阅主题: %s\n", g_cfg.topic);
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

int mqtt_publish(const char *asterix_text)
{
    if (!g_mosq || !g_connected) return -1;
    return mosquitto_publish(g_mosq, NULL, g_cfg.topic,
                             (int)strlen(asterix_text), asterix_text, 0, false);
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
