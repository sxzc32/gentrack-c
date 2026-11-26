/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 sxzc (xzc@example.com)
 */

/* sim_websocket.c —— 飞行仿真状态 WebSocket 推送服务（独立端口 7780）
 *
 * 架构（仿 websocket_server.c，但改为按 user_id 定向推送）：
 *   - 独立 lws_context，协议名 "gentrack-sim"，单服务线程循环 lws_service(ctx, 50ms)
 *   - 引擎线程(200ms 周期)调 sim_ws_publish_state(uid, json)
 *     → 找/建 g_user_msgs[uid] 槽位 → 锁外 malloc → 锁内置换指针+seq++
 *     → lws_callback_on_writable_all_protocol(线程安全)唤醒所有连接
 *   - LWS_CALLBACK_SERVER_WRITEABLE 回调(服务线程)按 session.user_id 查槽位
 *     → seq 差量发送(只发该连接未发的最新一条)
 *
 * 鉴权：WS 连接 URL 带 token（ws://host:7780/?token=xxx）
 *   - LWS_CALLBACK_FILTER_PROTOCOL_CONNECTION 解析 token + auth_verify_token
 *   - 失败返回非 0 拒绝握手（握手响应未发出，前端 onclose 立即触发）
 *
 * 线程安全：
 *   - lws_write 必须在服务线程回调内调用，故 publish 只做缓冲+触发
 *   - g_user_msgs 每槽位独立互斥锁，锁粒度 = 一次指针置换 / 一次 memcpy
 *   - g_write_buf 静态（单服务线程串行使用，无需加锁）
 */

#define _GNU_SOURCE
#include "sim_websocket.h"
#include "sim_engine.h"      /* SIM_MAX_SESSIONS */
#include "auth.h"

#include <libwebsockets.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>
#include <stdint.h>

#define SIM_WS_MAX_MSG        32768    /* 64 plans × ~250B ≈ 16KB，留余量 */
#define SIM_WS_SVC_TIMEOUT_MS 50
#define SIM_WS_RX_BUF_SIZE    4096
#define SIM_WS_TOKEN_MAX      256

/* per-WS-connection 数据（lws per-session user 区） */
typedef struct {
    int      user_id;         /* 鉴权通过后填入；<=0 表示未鉴权 */
    uint64_t last_sent_seq;   /* 该连接已发送的最新序号 */
} sim_ws_session_t;

/* per-user_id 消息缓冲槽位（独立于 g_sessions[]，按 user_id 线性查找） */
typedef struct {
    int             user_id;  /* 0 = 空槽 */
    char           *json;     /* 动态分配，NULL = 无消息 */
    int             json_len;
    uint64_t        seq;
    pthread_mutex_t mtx;
    int             mtx_inited;
} sim_ws_user_msg_t;

static sim_ws_user_msg_t g_user_msgs[SIM_MAX_SESSIONS];
static struct lws_context  *g_ctx = NULL;
static struct lws_protocols g_protocols[];           /* 前向声明 */
static pthread_t            g_svc_tid;
static int                  g_svc_running = 0;

/* 单服务线程，所有 WRITEABLE 回调串行执行 → 静态写缓冲无需加锁 */
static char g_write_buf[SIM_WS_MAX_MSG + LWS_PRE];

/* ---------- 协议回调(在 lws 服务线程中调用) ---------- */
static int sim_ws_callback(struct lws *wsi, enum lws_callback_reasons reason,
                           void *user, void *in, size_t len)
{
    sim_ws_session_t *sess = (sim_ws_session_t *)user;
    (void)in; (void)len;

    switch (reason) {

    case LWS_CALLBACK_FILTER_PROTOCOL_CONNECTION: {
        /* 握手响应发出前 —— 官方推荐拒绝鉴权失败连接的点 */
        char token[SIM_WS_TOKEN_MAX] = {0};
        const char *val = lws_get_urlarg_by_name(wsi, "token=",
                                                  token, sizeof(token) - 1);
        if (!val || !token[0]) {
            lwsl_notice("[sim-ws] 拒绝：URL 缺少 token\n");
            return -1;            /* 不发握手响应，直接断 */
        }
        int uid = auth_verify_token(token);
        if (uid <= 0) {
            lwsl_notice("[sim-ws] 拒绝：token 无效\n");
            return -1;
        }
        if (sess) sess->user_id = uid;     /* 暂存，ESTABLISHED 复用 */
        return 0;
    }

    case LWS_CALLBACK_ESTABLISHED: {
        if (!sess) break;
        /* 防御：FILTER 未跑或丢失 user_id → 重新校验 */
        if (sess->user_id <= 0) {
            char token[SIM_WS_TOKEN_MAX] = {0};
            const char *val = lws_get_urlarg_by_name(wsi, "token=",
                                                      token, sizeof(token) - 1);
            int uid = (val && token[0]) ? auth_verify_token(token) : 0;
            if (uid <= 0) {
                lwsl_notice("[sim-ws] ESTABLISHED 鉴权失败，关闭\n");
                return -1;       /* ESTABLISHED 返回非 0 → lws 关闭 */
            }
            sess->user_id = uid;
        }
        sess->last_sent_seq = 0;           /* 立即收下一条最新状态 */
        lwsl_notice("[sim-ws] user_id=%d 已连接\n", sess->user_id);
        return 0;
    }

    case LWS_CALLBACK_SERVER_WRITEABLE: {
        if (!sess || sess->user_id <= 0) break;

        /* 线性查找 user_id 对应槽位（最多 64 项，开销可忽略） */
        sim_ws_user_msg_t *slot = NULL;
        for (int i = 0; i < SIM_MAX_SESSIONS; i++) {
            if (g_user_msgs[i].user_id == sess->user_id) {
                slot = &g_user_msgs[i];
                break;
            }
        }
        if (!slot || !slot->mtx_inited) break;

        int      msg_len = 0;
        uint64_t cur_seq = 0;
        pthread_mutex_lock(&slot->mtx);
        cur_seq = slot->seq;
        if (cur_seq > sess->last_sent_seq && slot->json &&
            slot->json_len > 0 && slot->json_len <= SIM_WS_MAX_MSG) {
            memcpy(g_write_buf + LWS_PRE, slot->json, (size_t)slot->json_len);
            msg_len = slot->json_len;
        }
        pthread_mutex_unlock(&slot->mtx);

        if (msg_len <= 0) break;           /* 无新消息 */

        /* lws_write 要求缓冲前预留 LWS_PRE 字节 */
        int m = lws_write(wsi, (unsigned char *)g_write_buf + LWS_PRE,
                          (size_t)msg_len, LWS_WRITE_TEXT);
        if (m < 0) {
            lwsl_notice("[sim-ws] lws_write 失败\n");
            break;                  /* 失败不更新 seq，下次重试 */
        }
        sess->last_sent_seq = cur_seq;
        return 0;
    }

    case LWS_CALLBACK_RECEIVE:
        /* 单向推送，忽略客户端上报 */
        break;

    case LWS_CALLBACK_CLOSED:
        if (sess) sess->user_id = 0;       /* 防 wsi 复用残留 */
        lwsl_notice("[sim-ws] 连接已断开\n");
        return 0;

    default:
        break;
    }
    return 0;
}

/* ---------- 协议表 ---------- */
static struct lws_protocols g_protocols[] = {
    {
        "gentrack-sim",           /* 协议名（前端 new WebSocket(url, ['gentrack-sim']) 可指定） */
        sim_ws_callback,          /* 回调函数 */
        sizeof(sim_ws_session_t), /* per-session 数据大小 */
        SIM_WS_RX_BUF_SIZE,       /* rx 缓冲大小 */
        0,                        /* 协议 id */
        NULL,                     /* user 指针 */
        0                         /* tx 包大小(0=用默认) */
    },
    { NULL, NULL, 0, 0 }          /* 结束标记(兼容 lws 3.x/4.x) */
};

/* ---------- 服务线程 ---------- */
static void *sim_ws_service_thread(void *arg)
{
    (void)arg;
    while (g_svc_running) {
        lws_service(g_ctx, SIM_WS_SVC_TIMEOUT_MS);
    }
    return NULL;
}

/* ---------- 公共 API ---------- */

int sim_ws_start(int port)
{
    if (g_ctx) return 0;  /* 已启动 */

    /* 初始化 per-user 缓冲槽位 */
    for (int i = 0; i < SIM_MAX_SESSIONS; i++) {
        g_user_msgs[i].user_id = 0;
        g_user_msgs[i].json = NULL;
        g_user_msgs[i].json_len = 0;
        g_user_msgs[i].seq = 0;
        g_user_msgs[i].mtx_inited = 0;
    }

    struct lws_context_creation_info info;
    memset(&info, 0, sizeof(info));
    info.port     = port;
    info.protocols = g_protocols;
    info.gid      = -1;
    info.uid      = -1;

    g_ctx = lws_create_context(&info);
    if (!g_ctx) {
        fprintf(stderr, "[sim-ws] lws_create_context 失败\n");
        return -1;
    }

    g_svc_running = 1;
    if (pthread_create(&g_svc_tid, NULL, sim_ws_service_thread, NULL) != 0) {
        fprintf(stderr, "[sim-ws] 服务线程创建失败\n");
        lws_context_destroy(g_ctx);
        g_ctx = NULL;
        g_svc_running = 0;
        return -1;
    }

    printf("[sim-ws] 仿真 WebSocket 服务已启动, port=%d\n", port);
    return 0;
}

void sim_ws_stop(void)
{
    if (!g_ctx) return;
    g_svc_running = 0;
    pthread_join(g_svc_tid, NULL);
    lws_context_destroy(g_ctx);
    g_ctx = NULL;

    /* 释放所有 per-user 缓冲 */
    for (int i = 0; i < SIM_MAX_SESSIONS; i++) {
        if (g_user_msgs[i].mtx_inited) {
            pthread_mutex_lock(&g_user_msgs[i].mtx);
            free(g_user_msgs[i].json);
            g_user_msgs[i].json = NULL;
            g_user_msgs[i].user_id = 0;
            pthread_mutex_unlock(&g_user_msgs[i].mtx);
            pthread_mutex_destroy(&g_user_msgs[i].mtx);
            g_user_msgs[i].mtx_inited = 0;
        }
    }
    printf("[sim-ws] 仿真 WebSocket 服务已停止\n");
}

void sim_ws_publish_state(int user_id, const char *json, int len)
{
    if (!g_ctx || !json || user_id <= 0 || len <= 0 || len >= SIM_WS_MAX_MSG) return;

    /* 1. 找/建槽位（线性扫描 64 项） */
    sim_ws_user_msg_t *slot = NULL;
    for (int i = 0; i < SIM_MAX_SESSIONS; i++) {
        if (g_user_msgs[i].user_id == user_id) { slot = &g_user_msgs[i]; break; }
    }
    if (!slot) {
        for (int i = 0; i < SIM_MAX_SESSIONS; i++) {
            if (g_user_msgs[i].user_id == 0) {
                slot = &g_user_msgs[i];
                slot->user_id = user_id;
                pthread_mutex_init(&slot->mtx, NULL);
                slot->mtx_inited = 1;
                break;
            }
        }
    }
    if (!slot) return;   /* 槽位已满 */

    /* 2. 锁外 malloc 新缓冲（避免锁内分配） */
    char *new_buf = malloc((size_t)len);
    if (!new_buf) return;
    memcpy(new_buf, json, (size_t)len);

    /* 3. 锁内置换指针 + seq++ */
    pthread_mutex_lock(&slot->mtx);
    char *old = slot->json;
    slot->json = new_buf;
    slot->json_len = len;
    slot->seq++;
    pthread_mutex_unlock(&slot->mtx);
    free(old);                          /* 锁外 free 旧指针 */

    /* 4. 唤醒所有连接（每条连接在自己的 WRITEABLE 里按 user_id+seq 过滤） */
    lws_callback_on_writable_all_protocol(g_ctx, &g_protocols[0]);
}

void sim_ws_clear_user(int user_id)
{
    if (user_id <= 0) return;
    for (int i = 0; i < SIM_MAX_SESSIONS; i++) {
        if (g_user_msgs[i].user_id != user_id) continue;
        if (!g_user_msgs[i].mtx_inited) {
            /* 理论不会发生，防御 */
            g_user_msgs[i].user_id = 0;
            return;
        }
        pthread_mutex_lock(&g_user_msgs[i].mtx);
        char *old = g_user_msgs[i].json;
        g_user_msgs[i].json = NULL;
        g_user_msgs[i].json_len = 0;
        g_user_msgs[i].seq++;
        g_user_msgs[i].user_id = 0;
        pthread_mutex_unlock(&g_user_msgs[i].mtx);
        free(old);
        return;
    }
}
