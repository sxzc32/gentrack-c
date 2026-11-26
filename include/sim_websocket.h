/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 sxzc (xzc@example.com)
 */

#ifndef GENTRACK_SIM_WEBSOCKET_H
#define GENTRACK_SIM_WEBSOCKET_H

/* sim_websocket.h —— 飞行仿真状态 WebSocket 推送服务（独立端口 7780）
 *
 * 与 websocket_server.h(7779 全局广播) 的区别：
 *   - 按 user_id 定向推送：每个用户的仿真状态独立，互不串扰
 *   - WS 连接时 URL 携带 token 鉴权（ws://host:7780/?token=xxx）
 *   - per-user 消息缓冲 + seq 差量（仿 7779 模式，但按 user_id 隔离）
 *
 * 调用关系：
 *   - main.c: sim_ws_start / sim_ws_stop
 *   - sim_engine.c 引擎线程(200ms 周期): sim_ws_publish_state(user_id, json)
 *   - sim_engine.c 会话销毁/GC: sim_ws_clear_user(user_id)
 */

/* 启动/停止服务（main.c 调用）。
 * 返回 0=成功, -1=失败（非致命，主流程不退出） */
int  sim_ws_start(int port);
void sim_ws_stop(void);

/* 引擎线程：为指定 user_id 发布一条新状态 JSON（覆盖该 user 上次的缓冲）。
 * 非阻塞，json 为 caller 拥有（本函数内部做拷贝）。
 * 超过 SIM_WS_MAX_MSG 的消息直接丢弃（防御，正常应不发生）。 */
void sim_ws_publish_state(int user_id, const char *json, int len);

/* 会话销毁/GC 时清理该 user 的缓冲槽位（避免新连接拿到过期状态）。
 * 由 sim_session_clear / GC 调用。 */
void sim_ws_clear_user(int user_id);

#endif /* GENTRACK_SIM_WEBSOCKET_H */
