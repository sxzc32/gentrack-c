/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 sxzc (xzc@example.com)
 */

#ifndef GENTRACK_WEBSOCKET_SERVER_H
#define GENTRACK_WEBSOCKET_SERVER_H

/* 基于 libwebsockets 的 WebSocket 服务，向所有连接的客户端广播文本消息 */

int  websocket_start(int port);
void websocket_stop(void);

/* 向所有连接的客户端广播一条文本消息（非阻塞，内部拷贝） */
void websocket_broadcast(const char *text);

#endif /* GENTRACK_WEBSOCKET_SERVER_H */
