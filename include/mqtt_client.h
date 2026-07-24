#ifndef GENTRACK_MQTT_CLIENT_H
#define GENTRACK_MQTT_CLIENT_H

#include "config.h"
#include "adsb_codec.h"

/* 初始化 MQTT 客户端并订阅主题 */
int  mqtt_init(const MqttConfig *cfg);

/* 发布一条 ADSB Asterix 文本消息 */
int  mqtt_publish(const char *asterix_text);

/* 停止并清理 */
void mqtt_stop(void);

#endif /* GENTRACK_MQTT_CLIENT_H */
