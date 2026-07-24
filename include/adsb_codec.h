#ifndef GENTRACK_ADSB_CODEC_H
#define GENTRACK_ADSB_CODEC_H

#include <cJSON.h>

/* ADSB 报文结构（简化版，字段对应 adsb_messages 表） */
typedef struct {
    int    flight_plan_id;
    char   icao24[16];
    char   callsign[32];
    double lat;
    double lon;
    double alt;       /* 米 */
    double vel;       /* km/h */
    double heading;   /* 度 */
    double vrate;     /* m/s */
    double ts;        /* unix 时间戳 */
} AdsbMessage;

/* 把结构体编码为 JSON 字符串（caller 释放） */
char *adsb_encode(const AdsbMessage *m);

/* 把 JSON 字符串解析为结构体，返回 0 成功 */
int  adsb_decode(const char *json, AdsbMessage *out);

/* 把结构体转为 Asterix CAT21 风格的简短字符串（caller 释放）。
 * 这里采用简化的 "CAT21;icao;cs;lat;lon;alt;vel;hdg;vr;ts" 文本表示。 */
char *adsb_to_asterix(const AdsbMessage *m);

/* 从 Asterix 文本解析回结构体 */
int  adsb_from_asterix(const char *s, AdsbMessage *out);

#endif /* GENTRACK_ADSB_CODEC_H */
