# GenTrack Server

[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](./LICENSE)
[![C](https://img.shields.io/badge/language-C-blue.svg)](https://en.wikipedia.org/wiki/C_(programming_language))

> C 实现的飞行态势跟踪与冲突探测服务端。提供 REST API 管理航线/空域/告警，
> 实时 ADS-B 接收与解码，WebSocket 推流态势数据，内置模拟引擎支持飞行计划回放。
> 依赖 libmicrohttpd + libwebsockets + PostgreSQL + Redis + MQTT。

## 功能一览

| 模块 | 说明 |
|------|------|
| ADS-B 解码 | `adsb_codec.c`：1090ES 报文解码（DF17/DF18/DF20/DF21） |
| 航线管理 | REST CRUD，GeoJSON waypoints |
| 空域管理 | 多边形空域 + 分类规则 |
| 冲突告警 | `alerts.c`：空间相交检测 + 时间窗口过滤 |
| 态势推送 | WebSocket (`websocket_server.c`) 实时广播 tracks |
| 模拟引擎 | `sim_engine.c`：飞行计划回放 + 冲突回放，独立 WebSocket |
| REST API | `http_server.c`：用户认证/航线/空域/告警/模拟控制 |
| 调度器 | `plan_scheduler.c`：定时任务（轨迹清理、告警归档） |
| MQTT 接收 | `mqtt_client.c`：可选 ADS-B 外部上报接入 |

## 目录结构

```
gentrack-c/
├── src/              # C 源码（14 模块）
├── include/          # 头文件（14 个）
├── etc/              # 运行时配置（env/db/redis/mqtt）
├── sql/init.sql      # PostgreSQL 建表脚本
├── bin/gentrack.sh   # 启停脚本
└── Makefile          # gcc 编译（-Wall -Wextra -O2）
```

## 依赖

| 库 | 作用 |
|----|------|
| libmicrohttpd | HTTP REST 服务 |
| libwebsockets | WebSocket 实时态势推送 |
| libpq | PostgreSQL 客户端 |
| hiredis | Redis 客户端 |
| libmosquitto | MQTT 客户端 |
| cJSON | JSON 解析 |
| pthread | 多线程（HTTP/WS/模拟/MQTT/调度各独立线程） |

## 编译

```bash
make all        # 产物 bin/gentrack_server
make clean
```

## 配置

```bash
cp etc/db.cfg.example    etc/db.cfg
cp etc/redis.cfg.example etc/redis.cfg
cp etc/mqtt.cfg.example  etc/mqtt.cfg
cp etc/env.cfg.example   etc/env.cfg
```

PostgreSQL 初始化：

```bash
createdb gentrack
psql -d gentrack -f sql/init.sql
# PG15+ 额外授权
psql -d gentrack -c "GRANT CREATE ON SCHEMA public TO dbapp;"
```

## 运行

```bash
bash bin/gentrack.sh start     # HTTP :7778, WS :7779, Sim WS :7780
bash bin/gentrack.sh stop

# 或直接
export LD_LIBRARY_PATH=...
bin/gentrack_server
```

## API 速览

```
[POST]   /api/auth/login      用户登录
[POST]   /api/auth/register   用户注册
[GET]    /api/airspaces       空域列表
[POST]   /api/airspaces       创建空域
[GET]    /api/routes          航线列表
[POST]   /api/routes          创建航线
[GET]    /api/alerts          告警列表
[GET]    /api/sim/control     模拟开始/停止/暂停
[WS]     /ws                  实时态势数据
[WS]     /sim-ws              模拟态势数据
```

## 模拟引擎

内置模拟引擎支持：
- 飞行计划回放（导入/创建 → 开始 → 实时 WS 推流）
- 冲突回放（冲突检测 → 告警记录 → 回放轨迹）
- 协调面板（冲突处置方案）

## 前端

配套 Vue 3 前端见 [gentrack-vue](https://gitee.com/sxzc/gentrack-vue)。

## 贡献

见 [CONTRIBUTING.md](./CONTRIBUTING.md)。

## 安全

见 [SECURITY.md](./SECURITY.md)。

## 变更日志

见 [CHANGELOG.md](./CHANGELOG.md)。

## License

[MIT](./LICENSE) © sxzc
