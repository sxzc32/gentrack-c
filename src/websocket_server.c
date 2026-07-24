/* websocket_server.c —— 基于 libwebsockets 的 WebSocket 广播服务 */

#define _GNU_SOURCE
#include "websocket_server.h"

#include <libwebsockets.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

/* 待广播消息队列 */
typedef struct MsgNode {
    char *text;
    struct MsgNode *next;
} MsgNode;

static MsgNode *g_qhead = NULL;
static MsgNode *g_qtail = NULL;
static pthread_mutex_t g_qmtx = PTHREAD_MUTEX_INITIALIZER;

static struct lws_context *g_ctx = NULL;
static pthread_t g_thread;
static volatile int g_run = 0;

/* 会话列表（单进程演示，最多 64 个连接） */
#define MAX_CLIENTS 64
static struct lws *g_clients[MAX_CLIENTS];
static int g_nclients = 0;
static pthread_mutex_t g_cmtx = PTHREAD_MUTEX_INITIALIZER;

static int callback_ws(struct lws *wsi, enum lws_callback_reasons reason,
                       void *user, void *in, size_t len)
{
    (void)user; (void)in; (void)len;
    switch (reason) {
    case LWS_CALLBACK_ESTABLISHED:
        pthread_mutex_lock(&g_cmtx);
        if (g_nclients < MAX_CLIENTS) g_clients[g_nclients++] = wsi;
        pthread_mutex_unlock(&g_cmtx);
        printf("[ws] 客户端连接 (当前 %d)\n", g_nclients);
        break;
    case LWS_CALLBACK_CLOSED:
        pthread_mutex_lock(&g_cmtx);
        for (int i = 0; i < g_nclients; i++) {
            if (g_clients[i] == wsi) {
                g_clients[i] = g_clients[--g_nclients];
                break;
            }
        }
        pthread_mutex_unlock(&g_cmtx);
        printf("[ws] 客户端断开 (当前 %d)\n", g_nclients);
        break;
    case LWS_CALLBACK_RECEIVE:
        /* 演示：收到消息忽略（仅做服务端推送） */
        break;
    default:
        break;
    }
    return 0;
}

static struct lws_protocols g_protocols[] = {
    {
        "gentrack",          /* 协议名 */
        callback_ws,
        0,                   /* per-session data size */
        4096,                /* rx buffer */
        0, NULL, 0           /* id, user, tx_packet_size */
    },
    { NULL, NULL, 0, 0, 0, NULL, 0 }    /* 结束 */
};

static void *ws_thread(void *arg)
{
    (void)arg;
    while (g_run) {
        /* 处理网络事件，最多 100ms */
        lws_service(g_ctx, 100);

        /* 把队列中的消息广播给所有客户端 */
        MsgNode *node = NULL;
        pthread_mutex_lock(&g_qmtx);
        if (g_qhead) {
            node = g_qhead;
            g_qhead = g_qhead->next;
            if (!g_qhead) g_qtail = NULL;
        }
        pthread_mutex_unlock(&g_qmtx);

        if (node) {
            /* LWS 写入需要前置 LWS_PRE 字节 */
            size_t mlen = strlen(node->text);
            unsigned char *buf = malloc(LWS_PRE + mlen + 1);
            memcpy(buf + LWS_PRE, node->text, mlen);
            buf[LWS_PRE + mlen] = '\0';

            pthread_mutex_lock(&g_cmtx);
            int n = g_nclients;
            struct lws *clients[MAX_CLIENTS];
            memcpy(clients, g_clients, sizeof(struct lws *) * n);
            pthread_mutex_unlock(&g_cmtx);

            for (int i = 0; i < n; i++) {
                lws_write(clients[i], buf + LWS_PRE, mlen, LWS_WRITE_TEXT);
            }
            free(buf);
            free(node->text);
            free(node);
        }
    }
    return NULL;
}

int websocket_start(int port)
{
    struct lws_context_creation_info info;
    memset(&info, 0, sizeof(info));
    info.port = port;
    info.protocols = g_protocols;
    info.gid = -1;
    info.uid = -1;

    g_ctx = lws_create_context(&info);
    if (!g_ctx) {
        fprintf(stderr, "[ws] lws_create_context 失败\n");
        return -1;
    }
    g_run = 1;
    if (pthread_create(&g_thread, NULL, ws_thread, NULL) != 0) {
        fprintf(stderr, "[ws] 线程创建失败\n");
        lws_context_destroy(g_ctx);
        g_ctx = NULL;
        return -1;
    }
    printf("[ws] WebSocket 服务已启动，端口 %d\n", port);
    return 0;
}

void websocket_stop(void)
{
    g_run = 0;
    if (g_ctx) {
        pthread_join(g_thread, NULL);
        lws_context_destroy(g_ctx);
        g_ctx = NULL;
    }
    /* 清空队列 */
    pthread_mutex_lock(&g_qmtx);
    while (g_qhead) {
        MsgNode *n = g_qhead;
        g_qhead = g_qhead->next;
        free(n->text);
        free(n);
    }
    g_qtail = NULL;
    pthread_mutex_unlock(&g_qmtx);
}

void websocket_broadcast(const char *text)
{
    if (!text) return;
    MsgNode *node = malloc(sizeof(MsgNode));
    node->text = strdup(text);
    node->next = NULL;
    pthread_mutex_lock(&g_qmtx);
    if (g_qtail) g_qtail->next = node;
    else         g_qhead = node;
    g_qtail = node;
    pthread_mutex_unlock(&g_qmtx);
}
