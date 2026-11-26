/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 sxzc (xzc@example.com)
 */

/* adsb_codec.c —— ADSB 报文编解码
 *
 * CAT21 v2.6 (ASTERIX) 二进制编解码实现。
 * 参考: EUROCONTROL ASTERIX Category 21 v2.6 规范
 *
 * 本实现包含以下数据项 (UAP):
 *   I021/010 Data Source Identifier (SAC/SIC)
 *   I021/040 Target Report Descriptor
 *   I021/161 Track Number
 *   I021/071 Time of Day (High Precision)
 *   I021/130 Position in WGS-84 Co-ordinates
 *   I021/220 Target Identification (Callsign)
 *   I021/080 Target Address (ICAO24)
 *   I021/210 Calculated Track Barometric Altitude
 *   I021/160 Ground Vector (Ground Speed + Track Angle + Rate of Turn)
 */

#include "adsb_codec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>

/* ============================ JSON 编解码 ============================ */

char *adsb_encode(const AdsbMessage *m)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "flight_plan_id", m->flight_plan_id);
    cJSON_AddStringToObject(root, "icao24", m->icao24);
    cJSON_AddStringToObject(root, "callsign", m->callsign);
    cJSON_AddNumberToObject(root, "lat", m->lat);
    cJSON_AddNumberToObject(root, "lon", m->lon);
    cJSON_AddNumberToObject(root, "alt", m->alt);
    cJSON_AddNumberToObject(root, "vel", m->vel);
    cJSON_AddNumberToObject(root, "heading", m->heading);
    cJSON_AddNumberToObject(root, "vrate", m->vrate);
    cJSON_AddNumberToObject(root, "ts", m->ts);
    char *s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return s;
}

int adsb_decode(const char *json, AdsbMessage *out)
{
    if (!json || !out) return -1;
    memset(out, 0, sizeof(*out));
    cJSON *root = cJSON_Parse(json);
    if (!root) return -1;
    cJSON *j;
    if ((j = cJSON_GetObjectItem(root, "flight_plan_id"))) out->flight_plan_id = j->valueint;
    if ((j = cJSON_GetObjectItem(root, "icao24")))   snprintf(out->icao24, sizeof(out->icao24), "%s", j->valuestring);
    if ((j = cJSON_GetObjectItem(root, "callsign"))) snprintf(out->callsign, sizeof(out->callsign), "%s", j->valuestring ? j->valuestring : "");
    if ((j = cJSON_GetObjectItem(root, "lat")))     out->lat     = j->valuedouble;
    if ((j = cJSON_GetObjectItem(root, "lon")))     out->lon     = j->valuedouble;
    if ((j = cJSON_GetObjectItem(root, "alt")))     out->alt     = j->valuedouble;
    if ((j = cJSON_GetObjectItem(root, "vel")))     out->vel     = j->valuedouble;
    if ((j = cJSON_GetObjectItem(root, "heading"))) out->heading = j->valuedouble;
    if ((j = cJSON_GetObjectItem(root, "vrate")))   out->vrate   = j->valuedouble;
    if ((j = cJSON_GetObjectItem(root, "ts")))      out->ts      = j->valuedouble;
    cJSON_Delete(root);
    return 0;
}

/* ============================ CAT21 v2.6 二进制编解码 ============================ */

#define CAT21  0x15   /* ASTERIX Category 21 */

/* FSPEC 第一字节: FX=1, FRN1-7
 * bit7(FX)=1 bit6(I021/010)=1 bit5(I021/040)=1 bit4(I021/161)=1
 * bit3(I021/015)=0 bit2(I021/071)=1 bit1(I021/130)=1 bit0(I021/220)=1
 * = 11110111 = 0xF7
 */
#define FSPEC_BYTE1 0xF7

/* FSPEC 第二字节: FX=0, FRN8-14
 * bit7(FX)=0 bit6(I021/146)=0 bit5(I021/080)=1 bit4(I021/210)=1
 * bit3(I021/145)=0 bit2(I021/290)=0 bit1(I021/200)=0 bit0(I021/160)=1
 * = 00110001 = 0x31
 */
#define FSPEC_BYTE2 0x31

/* 大端写入辅助 */
static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (v >> 8) & 0xFF;
    p[1] = v & 0xFF;
}

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (v >> 24) & 0xFF;
    p[1] = (v >> 16) & 0xFF;
    p[2] = (v >> 8) & 0xFF;
    p[3] = v & 0xFF;
}

static uint16_t get_u16(const uint8_t *p)
{
    return ((uint16_t)p[0] << 8) | p[1];
}

static uint32_t get_u32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static uint32_t get_u24(const uint8_t *p)
{
    return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
}

/* ---------- ASTERIX 6-bit 字符表 ---------- */
/* 0: 空, 1-26: A-Z, 32: 空格, 48-57: 0-9 */
static uint8_t char_to_6bit(char c)
{
    if (c >= 'A' && c <= 'Z') return (uint8_t)(c - 'A' + 1);
    if (c >= 'a' && c <= 'z') return (uint8_t)(c - 'a' + 1);
    if (c >= '0' && c <= '9') return (uint8_t)(c - '0' + 48);
    return 32; /* 空格 */
}

static char sixbit_to_char(uint8_t val)
{
    if (val >= 1 && val <= 26)  return (char)('A' + val - 1);
    if (val >= 48 && val <= 57) return (char)('0' + val - 48);
    return ' ';
}

/* 编码 8 字符 callsign 到 6 字节 (48 bits, 每字符 6 bits) */
static void encode_callsign(const char *cs, uint8_t out[6])
{
    char padded[8] = {' ', ' ', ' ', ' ', ' ', ' ', ' ', ' '};
    size_t len = strlen(cs);
    if (len > 8) len = 8;
    memcpy(padded, cs, len);

    /* 8 字符 × 6 bits = 48 bits = 6 bytes */
    uint8_t bits[8];
    for (int i = 0; i < 8; i++)
        bits[i] = char_to_6bit(padded[i]);

    out[0] = (bits[0] << 2) | (bits[1] >> 4);
    out[1] = ((bits[1] & 0xF) << 4) | (bits[2] >> 2);
    out[2] = ((bits[2] & 0x3) << 6) | bits[3];
    out[3] = (bits[4] << 2) | (bits[5] >> 4);
    out[4] = ((bits[5] & 0xF) << 4) | (bits[6] >> 2);
    out[5] = ((bits[6] & 0x3) << 6) | bits[7];
}

/* 从 6 字节解码 8 字符 callsign */
static void decode_callsign(const uint8_t in[6], char out[9])
{
    uint8_t b[8];
    b[0] = (in[0] >> 2) & 0x3F;
    b[1] = ((in[0] & 0x03) << 4) | ((in[1] >> 4) & 0x0F);
    b[2] = ((in[1] & 0x0F) << 2) | ((in[2] >> 6) & 0x03);
    b[3] = in[2] & 0x3F;
    b[4] = (in[3] >> 2) & 0x3F;
    b[5] = ((in[3] & 0x03) << 4) | ((in[4] >> 4) & 0x0F);
    b[6] = ((in[4] & 0x0F) << 2) | ((in[5] >> 6) & 0x03);
    b[7] = in[5] & 0x3F;

    for (int i = 0; i < 8; i++)
        out[i] = sixbit_to_char(b[i]);
    out[8] = '\0';

    /* 去除尾部空格 */
    for (int i = 7; i >= 0 && out[i] == ' '; i--)
        out[i] = '\0';
}

/* 解析 ICAO24 十六进制字符串为 3 字节 */
static int parse_icao24(const char *hex, uint8_t out[3])
{
    unsigned int val = 0;
    if (sscanf(hex, "%x", &val) != 1) {
        out[0] = out[1] = out[2] = 0;
        return -1;
    }
    out[0] = (val >> 16) & 0xFF;
    out[1] = (val >> 8) & 0xFF;
    out[2] = val & 0xFF;
    return 0;
}

/* 3 字节 ICAO24 转十六进制字符串 */
static void format_icao24(const uint8_t in[3], char *out, size_t outlen)
{
    snprintf(out, outlen, "%02X%02X%02X", in[0], in[1], in[2]);
}

/* ---------- CAT21 v2.6 编码 ---------- */
/* 报文结构:
 *   [CAT=0x15][LEN(2B)][FSPEC1][FSPEC2]
 *   [I021/010 SAC SIC]                    (2B)
 *   [I021/040 TYP/RPT]                    (1B, FX=0)
 *   [I021/161 Track Number]               (2B)
 *   [I021/071 Time of Day High Precision] (3B)
 *   [I021/130 Latitude Longitude]         (8B)
 *   [I021/220 Target Identification]      (6B)
 *   [I021/080 Target Address]             (3B)
 *   [I021/210 Barometric Altitude]        (2B)
 *   [I021/160 Ground Vector]              (5B)
 * 总计: 1 + 2 + 2 + 2 + 1 + 2 + 3 + 8 + 6 + 3 + 2 + 5 = 37 bytes
 */
#define CAT21_PAYLOAD_SIZE 34  /* 不含 CAT 和 LEN */

int cat21_encode(const AdsbMessage *m, uint8_t *out, size_t maxlen)
{
    if (!m || !out) return -1;

    /* CAT21 + LEN(2) + FSPEC(2) + 数据项(34) = 39 bytes */
    if (maxlen < 39) return -1;

    size_t off = 0;

    /* CAT */
    out[off++] = CAT21;

    /* LEN (占位，最后回填) */
    size_t len_pos = off;
    out[off++] = 0;
    out[off++] = 0;

    /* FSPEC */
    out[off++] = FSPEC_BYTE1;
    out[off++] = FSPEC_BYTE2;

    /* I021/010 Data Source Identifier: SAC=0, SIC=0 */
    out[off++] = 0;  /* SAC */
    out[off++] = 0;  /* SIC */

    /* I021/040 Target Report Descriptor: ATP=0, ARC=0, RC=0, RAB=0, FX=0 */
    out[off++] = 0x00;

    /* I021/161 Track Number (2B big-endian) */
    uint16_t track_num = (uint16_t)(m->flight_plan_id & 0xFFFF);
    if (track_num == 0) track_num = 1;
    put_u16(out + off, track_num);
    off += 2;

    /* I021/071 Time of Day High Precision (3B)
     * 自午夜 UTC 起的秒数 × 128，取低 24 位 */
    time_t t = (time_t)m->ts;
    struct tm *utc = gmtime(&t);
    double sec_of_day = utc->tm_hour * 3600.0 + utc->tm_min * 60.0 + utc->tm_sec;
    uint32_t tod = (uint32_t)(sec_of_day * 128.0) & 0xFFFFFF;
    out[off++] = (tod >> 16) & 0xFF;
    out[off++] = (tod >> 8) & 0xFF;
    out[off++] = tod & 0xFF;

    /* I021/130 Position in WGS-84 (8B: 4B lat + 4B lon)
     * LSB = 180 / 2^31 度, 有符号 */
    int32_t lat_val = (int32_t)(m->lat * (2147483648.0 / 180.0));
    int32_t lon_val = (int32_t)(m->lon * (2147483648.0 / 180.0));
    put_u32(out + off, (uint32_t)lat_val); off += 4;
    put_u32(out + off, (uint32_t)lon_val); off += 4;

    /* I021/220 Target Identification (6B, 8 字符 × 6 bits) */
    encode_callsign(m->callsign, out + off);
    off += 6;

    /* I021/080 Target Address (3B, ICAO24) */
    uint8_t icao[3];
    parse_icao24(m->icao24, icao);
    out[off++] = icao[0];
    out[off++] = icao[1];
    out[off++] = icao[2];

    /* I021/210 Calculated Track Barometric Altitude (2B, 有符号)
     * LSB = 25 ft, 补码表示
     * alt_ft = alt_m × 3.28084 */
    double alt_ft = m->alt * 3.28084;
    int16_t alt_val = (int16_t)lround(alt_ft / 25.0);
    put_u16(out + off, (uint16_t)alt_val);
    off += 2;

    /* I021/160 Ground Vector (5B)
     *   Ground Speed (2B): LSB = 1 NM/h (knot), vel_m/s × 1.94384
     *   Track Angle (2B): LSB = 360/2^16 度, heading × 2^16 / 360
     *   Rate of Turn (1B): 有符号, LSB = 1/4 °/s, 直飞 = 0 */
    uint16_t gs = (uint16_t)lround(m->vel * 1.94384);
    uint16_t ta = (uint16_t)lround(m->heading * 65536.0 / 360.0);
    put_u16(out + off, gs); off += 2;
    put_u16(out + off, ta); off += 2;
    out[off++] = 0;  /* Rate of Turn = 0 (直飞) */

    /* 回填 LEN (整个报文长度含 CAT 和 LEN 自身) */
    uint16_t total = (uint16_t)off;
    out[len_pos]     = (total >> 8) & 0xFF;
    out[len_pos + 1] = total & 0xFF;

    return (int)off;
}

/* ---------- CAT21 v2.6 解码 ---------- */
int cat21_decode(const uint8_t *data, size_t len, AdsbMessage *out)
{
    if (!data || !out || len < 4) return -1;
    memset(out, 0, sizeof(*out));

    /* CAT */
    if (data[0] != CAT21) return -1;

    /* LEN */
    uint16_t total = get_u16(data + 1);
    if (total != len || total < 4) return -1;

    size_t off = 3;  /* 跳过 CAT(1) + LEN(2) */

    /* FSPEC */
    uint8_t fspec1 = data[off++];
    uint8_t fspec2 = 0;
    if (fspec1 & 0x80) {  /* FX=1, 有第二字节 */
        if (off >= len) return -1;
        fspec2 = data[off++];
    }

    /* I021/010 Data Source Identifier (FRN1) */
    if (fspec1 & 0x40) {
        if (off + 2 > len) return -1;
        /* SAC=data[off], SIC=data[off+1] — 暂不使用 */
        off += 2;
    }

    /* I021/040 Target Report Descriptor (FRN2) */
    if (fspec1 & 0x20) {
        if (off >= len) return -1;
        uint8_t trd = data[off++];
        /* 若 FX=1 需读第二 extent */
        while (trd & 0x01) {
            if (off >= len) return -1;
            trd = data[off++];
        }
    }

    /* I021/161 Track Number (FRN3) */
    if (fspec1 & 0x10) {
        if (off + 2 > len) return -1;
        uint16_t tn = get_u16(data + off);
        out->flight_plan_id = tn;
        off += 2;
    }

    /* FRN4 = I021/015 Service Identification (1B) — 当前 FSPEC 中为 0, 跳过 */
    if (fspec1 & 0x08) {
        if (off >= len) return -1;
        off += 1;
    }

    /* I021/071 Time of Day High Precision (FRN5, 3B) */
    if (fspec1 & 0x04) {
        if (off + 3 > len) return -1;
        uint32_t tod = get_u24(data + off);
        off += 3;
        /* 转换为当天 unix 时间戳 */
        time_t now = time(NULL);
        struct tm *utc = gmtime(&now);
        utc->tm_hour = 0; utc->tm_min = 0; utc->tm_sec = 0;
        double sec_of_day = tod / 128.0;
        out->ts = (double)mktime(utc) + sec_of_day;
    }

    /* I021/130 Position in WGS-84 (FRN6, 8B) */
    if (fspec1 & 0x02) {
        if (off + 8 > len) return -1;
        int32_t lat_val = (int32_t)get_u32(data + off);
        int32_t lon_val = (int32_t)get_u32(data + off + 4);
        out->lat = lat_val * (180.0 / 2147483648.0);
        out->lon = lon_val * (180.0 / 2147483648.0);
        off += 8;
    }

    /* I021/220 Target Identification (FRN7, 6B) */
    if (fspec1 & 0x01) {
        if (off + 6 > len) return -1;
        decode_callsign(data + off, out->callsign);
        off += 6;
    }

    /* ---- FSPEC 第二字节 ---- */

    /* FRN8 = I021/146 Met Information — 当前为 0, 跳过 */
    if (fspec2 & 0x40) {
        /* 变长, 跳过实现（项目不使用） */
        return -1;
    }

    /* I021/080 Target Address (FRN9, 3B) */
    if (fspec2 & 0x20) {
        if (off + 3 > len) return -1;
        format_icao24(data + off, out->icao24, sizeof(out->icao24));
        off += 3;
    }

    /* I021/210 Calculated Track Barometric Altitude (FRN10, 2B) */
    if (fspec2 & 0x10) {
        if (off + 2 > len) return -1;
        int16_t alt_val = (int16_t)get_u16(data + off);
        off += 2;
        /* 25 ft → 米: alt_m = alt_val × 25 / 3.28084 */
        out->alt = alt_val * 25.0 / 3.28084;
    }

    /* FRN11 = I021/145 Flight Level — 当前为 0, 跳过 */
    if (fspec2 & 0x08) {
        if (off + 2 > len) return -1;
        off += 2;
    }

    /* FRN12 = I021/290 ACAS — 当前为 0, 跳过 */
    /* FRN13 = I021/200 Mode S — 当前为 0, 跳过 */

    /* I021/160 Ground Vector (FRN14, 5B) */
    if (fspec2 & 0x01) {
        if (off + 5 > len) return -1;
        uint16_t gs = get_u16(data + off);
        uint16_t ta = get_u16(data + off + 2);
        /* int8_t rot = (int8_t)data[off + 4]; */  /* Rate of Turn */
        off += 5;
        /* knot → m/s: vel = gs / 1.94384 */
        out->vel = gs / 1.94384;
        /* heading = ta × 360 / 2^16 */
        out->heading = ta * 360.0 / 65536.0;
    }

    /* vrate 未包含在本 UAP 子集中，保持 0 */
    out->vrate = 0;

    return 0;
}

/* ---------- CAT21 Hex 字符串编解码 ---------- */

static char *bin_to_hex(const uint8_t *data, int len)
{
    char *hex = malloc(len * 2 + 1);
    if (!hex) return NULL;
    for (int i = 0; i < len; i++)
        snprintf(hex + i * 2, 3, "%02X", data[i]);
    hex[len * 2] = '\0';
    return hex;
}

static int hex_to_bin(const char *hex, uint8_t *out, size_t maxlen)
{
    size_t hexlen = strlen(hex);
    if (hexlen % 2 != 0) return -1;
    size_t binlen = hexlen / 2;
    if (binlen > maxlen) return -1;
    for (size_t i = 0; i < binlen; i++) {
        unsigned int b;
        if (sscanf(hex + i * 2, "%2x", &b) != 1) return -1;
        out[i] = (uint8_t)b;
    }
    return (int)binlen;
}

char *cat21_to_hex(const AdsbMessage *m)
{
    uint8_t buf[256];
    int len = cat21_encode(m, buf, sizeof(buf));
    if (len < 0) return NULL;
    return bin_to_hex(buf, len);
}

int cat21_from_hex(const char *hex, AdsbMessage *out)
{
    if (!hex || !out) return -1;
    uint8_t buf[512];
    int len = hex_to_bin(hex, buf, sizeof(buf));
    if (len < 0) return -1;
    return cat21_decode(buf, (size_t)len, out);
}
