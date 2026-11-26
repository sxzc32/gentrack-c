/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 sxzc (xzc@example.com)
 */

#ifndef GENTRACK_MQTT_CLIENT_H
#define GENTRACK_MQTT_CLIENT_H

#include "config.h"
#include "adsb_codec.h"

/* 初始化 MQTT 客户端并订阅主题 */
int  mqtt_init(const MqttConfig *cfg);

/* 发布一条 CAT21 v2.6 二进制报文(hex 字符串) */
int  mqtt_publish(const char *cat21_hex);

/* 停止并清理 */
void mqtt_stop(void);

#endif /* GENTRACK_MQTT_CLIENT_H */
