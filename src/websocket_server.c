/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 sxzc (xzc@example.com)
 */

/* websocket_server.c —— 基于 libwebsockets 的 WebSocket 长连接广播服务
 *
 * 架构：
 *   - 主服务线程循环调用 lws_service(ctx, 50ms) 驱动事件循环
 *   - 其他线程(track_generator/mqtt_client/alerts/http_server)调 websocket_broadcast()
 *     → 消息入队(链表,加锁) + lws_callback_on_writable_all_protocol(线程安全)触发写回调
 *   - LWS_CALLBACK_SERVER_WRITEABLE 回调(在服务线程)中按 per-session seq 差量发送
 *
 * 消息可靠性：每条消息带递增 seq，per-session 记录 last_sent_seq，
 *   WRITEABLE 时从队列找 seq>last_sent_seq 的消息逐条发送，保证每个客户端不丢消息。
 *
 * 队列模型(替代旧的单缓冲覆盖模型)：
 *   - 旧：g_msg_buf[8192] 单缓冲，多架飞机同时 broadcast 时后者覆盖前者，前端每秒只收到 1 条
 *   - 新：链表队列，每条消息独立节点，WS 服务线程逐条发送，6 架飞机 1Hz 可全部送达
 *   - 队列上限 WS_MAX_QUEUE，超过则丢弃最旧消息(前端慢时只保留最新，航迹场景可接受)
 *
 * 线程安全：lws_write 必须在服务线程调用(回调内)，故 broadcast 只做入队+触发，
 *   实际 lws_write 在回调中执行；队列用互斥锁保护。
 */

#define _GNU_SOURCE
#include "websocket_server.h"
#include "alerts.h"

#include <libwebsockets.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>
#include <stdint.h>

#define WS_MAX_MSG         8192          /* 单条消息上限(CAT21 hex 最长约 200B) */
#define WS_SVC_TIMEOUT_MS  50            /* lws_service 超时，决定事件循环粒度 */
#define WS_RX_BUF_SIZE     4096          /* 接收缓冲(客户端几乎不发数据，小即可) */
#define WS_MAX_QUEUE       1024          /* 队列上限，超过丢弃最旧消息(防内存溢出) */

/* per-session 数据：记录该客户端已发送的最新消息序号 */
typedef struct {
    uint64_t last_sent_seq;
    char    *snapshot;       /* 新连接的活跃告警快照(含 LWS_PRE 前缀空间)，发完释放 */
    int      snapshot_len;   /* 快照长度(不含 LWS_PRE) */
    int      snapshot_sent;  /* 快照是否已发送 */
} ws_session_t;

/* ---------- 消息队列(链表) ---------- */
typedef struct ws_msg_node {
    char               *data;   /* malloc 分配，含 LWS_PRE 前缀 */
    int                 len;    /* 消息长度(不含 LWS_PRE) */
    uint64_t            seq;    /* 全局递增序号 */
    struct ws_msg_node *next;
} ws_msg_node_t;

static ws_msg_node_t  *g_q_head = NULL;   /* 队首(最旧) */
static ws_msg_node_t  *g_q_tail = NULL;   /* 队尾(最新) */
static int             g_q_count = 0;
static uint64_t        g_next_seq = 1;    /* 下一个分配的序号 */
static pthread_mutex_t g_q_mtx = PTHREAD_MUTEX_INITIALIZER;

static struct lws_context  *g_ctx = NULL;
static struct lws_protocols g_protocols[];           /* 前向声明 */
static pthread_t            g_svc_tid;
static int                  g_svc_running = 0;

/* 单服务线程串行使用，无需加锁 */
static char g_write_buf[WS_MAX_MSG + LWS_PRE];

/* ---------- 协议回调(在 lws 服务线程中调用) ---------- */
static int ws_callback(struct lws *wsi, enum lws_callback_reasons reason,
                       void *user, void *in, size_t len)
{
    ws_session_t *sess = (ws_session_t *)user;
    (void)in; (void)len;

    switch (reason) {
    case LWS_CALLBACK_ESTABLISHED:
        /* 新客户端连入：跳过积压消息，只接收连接后的新航迹。
         * 前端通过 /api/adsb/latest 获取初始位置，不依赖 WS 历史数据，
         * 避免长时间运行后新连接排空数百条积压消息导致页面卡顿。 */
        if (sess) {
            pthread_mutex_lock(&g_q_mtx);
            sess->last_sent_seq = g_next_seq > 0 ? g_next_seq - 1 : 0;
            pthread_mutex_unlock(&g_q_mtx);
            /* 生成活跃告警快照，供新客户端初始化告警列表(纯 WS，无需 GET 轮询) */
            sess->snapshot_sent = 0;
            sess->snapshot = NULL;
            sess->snapshot_len = 0;
            char *json = alert_active_snapshot();
            if (json) {
                int jlen = (int)strlen(json);
                if (jlen > 0) {
                    /* lws_write 要求缓冲前预留 LWS_PRE 字节 */
                    sess->snapshot = malloc((size_t)jlen + LWS_PRE);
                    if (sess->snapshot) {
                        memcpy(sess->snapshot + LWS_PRE, json, (size_t)jlen);
                        sess->snapshot_len = jlen;
                    }
                }
                free(json);
            }
            /* 触发 WRITEABLE 回调发送快照 */
            lws_callback_on_writable(wsi);
        }
        lwsl_notice("[ws] 客户端已连接\n");
        break;

    case LWS_CALLBACK_SERVER_WRITEABLE: {
        if (!sess) break;

        /* 1. 优先发送活跃告警快照(新连接首次)，发完释放 */
        if (sess->snapshot && !sess->snapshot_sent) {
            int sm = lws_write(wsi, (unsigned char *)sess->snapshot + LWS_PRE,
                               (size_t)sess->snapshot_len, LWS_WRITE_TEXT);
            if (sm >= 0) sess->snapshot_sent = 1;
            /* 快照无论成功与否都释放(失败则前端缺初始数据，后续靠增量 on/off 补) */
            free(sess->snapshot);
            sess->snapshot = NULL;
            sess->snapshot_len = 0;
            /* 快照发完后继续检查队列消息(不 break) */
        }

        /* 2. 从队列找 seq > last_sent_seq 的消息(逐条发送) */
        int      msg_len = 0;
        uint64_t msg_seq = 0;
        pthread_mutex_lock(&g_q_mtx);
        ws_msg_node_t *node = g_q_head;
        while (node && node->seq <= sess->last_sent_seq) node = node->next;
        if (node) {
            memcpy(g_write_buf + LWS_PRE, node->data + LWS_PRE, (size_t)node->len);
            msg_len = node->len;
            msg_seq = node->seq;
        }
        pthread_mutex_unlock(&g_q_mtx);

        if (msg_len <= 0) break;  /* 无新消息 */

        /* lws_write 要求缓冲前预留 LWS_PRE 字节 */
        int m = lws_write(wsi, (unsigned char *)g_write_buf + LWS_PRE,
                          (size_t)msg_len, LWS_WRITE_TEXT);
        if (m < 0) {
            /* 写失败：不更新序号，下次 WRITEABLE 重试 */
            lwsl_notice("[ws] lws_write 失败\n");
            break;
        }
        sess->last_sent_seq = msg_seq;

        /* 3. 如果队列里还有未发送的消息，请求下次 WRITEABLE(立即触发，不等 50ms) */
        int has_more = 0;
        pthread_mutex_lock(&g_q_mtx);
        ws_msg_node_t *p = g_q_head;
        while (p && p->seq <= msg_seq) p = p->next;
        if (p) has_more = 1;
        pthread_mutex_unlock(&g_q_mtx);
        if (has_more) lws_callback_on_writable(wsi);
        break;
    }

    case LWS_CALLBACK_RECEIVE:
        /* 忽略客户端发来的数据(本服务仅做单向广播) */
        break;

    case LWS_CALLBACK_CLOSED:
        /* 释放未发送的快照内存(客户端在快照发出前断开) */
        if (sess && sess->snapshot) {
            free(sess->snapshot);
            sess->snapshot = NULL;
        }
        lwsl_notice("[ws] 客户端已断开\n");
        break;

    default:
        break;
    }
    return 0;
}

/* ---------- 协议表 ---------- */
static struct lws_protocols g_protocols[] = {
    {
        "gentrack",               /* 协议名(前端 new WebSocket(url) 不指定时用默认) */
        ws_callback,              /* 回调函数 */
        sizeof(ws_session_t),     /* per-session 数据大小 */
        WS_RX_BUF_SIZE,           /* rx 缓冲大小 */
        0,                        /* 协议 id */
        NULL,                     /* user 指针 */
        0                         /* tx 包大小(0=用默认) */
    },
    { NULL, NULL, 0, 0 }          /* 结束标记(兼容 lws 3.x/4.x) */
};

/* ---------- 服务线程 ---------- */
static void *ws_service_thread(void *arg)
{
    (void)arg;
    while (g_svc_running) {
        /* lws_service 内部处理 accept/read/write/close 事件，超时 50ms 返回 */
        lws_service(g_ctx, WS_SVC_TIMEOUT_MS);
    }
    return NULL;
}

/* ---------- 公共 API ---------- */

int websocket_start(int port)
{
    if (g_ctx) return 0;  /* 已启动 */

    struct lws_context_creation_info info;
    memset(&info, 0, sizeof(info));
    info.port     = port;
    info.protocols = g_protocols;
    info.gid      = -1;
    info.uid      = -1;

    g_ctx = lws_create_context(&info);
    if (!g_ctx) {
        fprintf(stderr, "[ws] lws_create_context 失败\n");
        return -1;
    }

    g_svc_running = 1;
    if (pthread_create(&g_svc_tid, NULL, ws_service_thread, NULL) != 0) {
        fprintf(stderr, "[ws] 服务线程创建失败\n");
        lws_context_destroy(g_ctx);
        g_ctx = NULL;
        g_svc_running = 0;
        return -1;
    }

    printf("[ws] WebSocket 服务已启动, port=%d (队列模式)\n", port);
    return 0;
}

void websocket_stop(void)
{
    if (!g_ctx) return;
    g_svc_running = 0;
    pthread_join(g_svc_tid, NULL);
    lws_context_destroy(g_ctx);
    g_ctx = NULL;

    /* 清理消息队列 */
    pthread_mutex_lock(&g_q_mtx);
    while (g_q_head) {
        ws_msg_node_t *old = g_q_head;
        g_q_head = old->next;
        free(old->data);
        free(old);
    }
    g_q_tail = NULL;
    g_q_count = 0;
    pthread_mutex_unlock(&g_q_mtx);

    printf("[ws] WebSocket 服务已停止\n");
}

void websocket_broadcast(const char *text)
{
    if (!g_ctx || !text) return;
    int len = (int)strlen(text);
    if (len <= 0 || len >= WS_MAX_MSG) return;

    /* 分配队列节点(锁外 malloc，避免锁内分配) */
    ws_msg_node_t *node = malloc(sizeof(ws_msg_node_t));
    if (!node) return;
    node->data = malloc((size_t)len + LWS_PRE);
    if (!node->data) { free(node); return; }
    memcpy(node->data + LWS_PRE, text, (size_t)len);
    node->len = len;
    node->next = NULL;

    /* 入队 + 分配 seq */
    pthread_mutex_lock(&g_q_mtx);
    node->seq = g_next_seq++;
    if (g_q_tail) g_q_tail->next = node;
    else          g_q_head = node;
    g_q_tail = node;
    g_q_count++;

    /* 队列上限：丢弃最旧消息(前端慢时只保留最新，航迹场景丢旧点可接受) */
    while (g_q_count > WS_MAX_QUEUE) {
        ws_msg_node_t *old = g_q_head;
        g_q_head = old->next;
        if (!g_q_head) g_q_tail = NULL;
        g_q_count--;
        free(old->data);
        free(old);
    }
    pthread_mutex_unlock(&g_q_mtx);

    /* 触发所有客户端的 SERVER_WRITEABLE 回调(内部线程安全)。
     * 实际 lws_write 在服务线程的回调中执行，避免跨线程调用。 */
    lws_callback_on_writable_all_protocol(g_ctx, &g_protocols[0]);
}
