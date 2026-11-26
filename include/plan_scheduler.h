/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 sxzc (xzc@example.com)
 */

#ifndef GENTRACK_PLAN_SCHEDULER_H
#define GENTRACK_PLAN_SCHEDULER_H

/* 计划调度后台线程：5s 轮询 status='scheduled' 且到点的飞行计划，
 * 通过 SQL CAS 抢占(db_plan_claim_scheduled)后调用 track_start 真实启动。
 * 倍速播放仅作用于前端虚拟时钟，真实调度始终按 wall clock 1x 触发。 */
int  plan_scheduler_start(void);
void plan_scheduler_stop(void);

#endif /* GENTRACK_PLAN_SCHEDULER_H */
