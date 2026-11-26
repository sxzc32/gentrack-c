/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 sxzc (xzc@example.com)
 */

/* plan_scheduler.c —— 飞行计划定时调度后台线程
 *
 * 5s 轮询 status='scheduled' 的飞行计划，对 start_time 已到(且在 5min 窗口内)的计划，
 * 通过 SQL CAS(db_plan_claim_scheduled) 原子抢占为 running 后调用 track_start 真实启动。
 *
 * 设计要点：
 *  - CAS 抢占避免调度线程多轮询周期内、或与用户手动 h_plan_start 重复触发同一计划
 *    (track_start 自身不检查 g_running，需靠状态抢占保证幂等)
 *  - 5min 窗口(start_time > now-300)是有意 fail-safe，避免服务重启时批量触发过期计划
 *  - track_start 失败则状态回 'created'，让用户重新调度
 *  - 倍速播放仅作用于前端虚拟时钟，真实调度始终按 wall clock 1x 触发
 */

#define _GNU_SOURCE
#include "plan_scheduler.h"
#include "database.h"
#include "track_generator.h"

#include <cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>

#define SCHED_INTERVAL_S 5.0    /* 轮询间隔(秒) */
#define SCHED_WINDOW_S   300.0  /* start_time 在 [now-5min, now] 内才触发 */

static int             g_sched_running = 0;
static pthread_t       g_sched_tid = 0;

static void *scheduler_thread(void *arg)
{
    (void)arg;
    printf("[sched] 计划调度线程已启动 (轮询 %.0fs, 触发窗口 %.0fs)\n",
           SCHED_INTERVAL_S, SCHED_WINDOW_S);
    while (g_sched_running) {
        time_t now = time(NULL);
        char *json = db_plan_list_scheduled();   /* [{id, start_epoch}] */
        if (json) {
            cJSON *arr = cJSON_Parse(json);
            free(json);
            if (arr && cJSON_IsArray(arr)) {
                cJSON *it;
                cJSON_ArrayForEach(it, arr) {
                    cJSON *jid = cJSON_GetObjectItem(it, "id");
                    cJSON *jep = cJSON_GetObjectItem(it, "start_epoch");
                    if (!jid || !jep) continue;
                    int pid = jid->valueint;
                    double start_epoch = jep->valuedouble;
                    if (start_epoch <= (double)now &&
                        start_epoch > (double)now - SCHED_WINDOW_S) {
                        /* 原子抢占：成功返回 1 才启动，已被抢占(0)则跳过 */
                        if (db_plan_claim_scheduled(pid) == 1) {
                            printf("[sched] 触发计划 %d (start_time=%.0f)\n", pid, start_epoch);
                            if (track_start(pid, NULL, 0) != 0) {
                                fprintf(stderr, "[sched] 计划 %d 启动失败(可能禁飞区拦截)，状态回 created\n", pid);
                                db_plan_update_status(pid, "created");
                            }
                        }
                    }
                }
            }
            if (arr) cJSON_Delete(arr);
        }
        usleep((useconds_t)(SCHED_INTERVAL_S * 1000000));
    }
    return NULL;
}

int plan_scheduler_start(void)
{
    if (g_sched_running) return 0;

    /* fail-safe: 后端重启后内存航迹线程已丢失，DB 里残留的 status='running' 计划
     * 会变成"幽灵 running"(显示运行中但无线程/无报文，无法被 plan_scheduler 重新触发)。
     * 启动时统一重置为 'stopped'，让用户在 Plans.vue 看到真实状态。 */
    int n = db_plan_reset_stale_running();
    if (n > 0)
        printf("[sched] 启动清理: %d 个幽灵 running 计划重置为 stopped\n", n);

    g_sched_running = 1;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_JOINABLE);
    int r = pthread_create(&g_sched_tid, &attr, scheduler_thread, NULL);
    pthread_attr_destroy(&attr);
    if (r != 0) { g_sched_running = 0; return -1; }
    return 0;
}

void plan_scheduler_stop(void)
{
    g_sched_running = 0;
    if (g_sched_tid) {
        pthread_join(g_sched_tid, NULL);
        g_sched_tid = 0;
    }
}
