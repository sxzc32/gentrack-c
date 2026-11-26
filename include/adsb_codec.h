/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 sxzc (xzc@example.com)
 */

#ifndef GENTRACK_ADSB_CODEC_H
#define GENTRACK_ADSB_CODEC_H

#include <stdint.h>
#include <stddef.h>
#include <cJSON.h>

/* ADSB 报文结构（字段对应 adsb_messages 表） */
typedef struct {
    int    flight_plan_id;
    char   icao24[16];   /* ICAO24 十六进制字符串，如 "A1B2C3" */
    char   callsign[32];
    double lat;
    double lon;
    double alt;       /* 米 */
    double vel;       /* m/s */
    double heading;   /* 度 (0-360, 正北顺时针) */
    double vrate;     /* m/s */
    double ts;        /* unix 时间戳 */
} AdsbMessage;

/* ---------- JSON 编解码（保留兼容） ---------- */
char *adsb_encode(const AdsbMessage *m);
int   adsb_decode(const char *json, AdsbMessage *out);

/* ---------- ASTERIX CAT21 v2.6 二进制编解码 ---------- */

/* 编码为 CAT21 v2.6 二进制报文，返回写入字节数，<0 失败 */
int cat21_encode(const AdsbMessage *m, uint8_t *out, size_t maxlen);

/* 从 CAT21 v2.6 二进制报文解码，返回 0 成功，<0 失败 */
int cat21_decode(const uint8_t *data, size_t len, AdsbMessage *out);

/* 编码为 CAT21 v2.6 二进制并转为十六进制字符串（caller 释放） */
char *cat21_to_hex(const AdsbMessage *m);

/* 从十六进制字符串解码 CAT21 v2.6 报文，返回 0 成功 */
int cat21_from_hex(const char *hex, AdsbMessage *out);

#endif /* GENTRACK_ADSB_CODEC_H */
