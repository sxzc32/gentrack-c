/* websocket_server.c —— WebSocket 广播服务
 * libwebsockets 未安装时使用空实现，功能不可用但不影响编译。
 * main.c 中已将 WebSocket 启动失败标记为非致命。 */

#define _GNU_SOURCE
#include "websocket_server.h"

#include <stdio.h>
#include <string.h>

int websocket_start(int port)
{
    (void)port;
    fprintf(stderr, "[ws] libwebsockets 未安装，WebSocket 服务不可用\n");
    return -1;
}

void websocket_stop(void)
{
    /* 空实现 */
}

void websocket_broadcast(const char *text)
{
    /* 空实现：WebSocket 不可用时静默忽略 */
    (void)text;
}
