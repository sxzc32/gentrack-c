# Changelog

## [Unreleased]

### Added

- 无

---

## [1.0.0] - 2026-11-26

### Added

- 初始开源版本
- ADS-B 1090ES 解码（DF17/DF18/DF20/DF21）
- REST API：用户认证、航线 CRUD、空域 CRUD、告警查询
- WebSocket 实时态势推送（`/ws`）
- 模拟引擎：飞行计划回放 + 冲突回放（`/sim-ws`）
- 冲突告警检测 + 时间窗口过滤
- MQTT 可选 ADS-B 外部接入
- 调度器：轨迹清理 + 告警归档

### Security

- 所有 etc/*.cfg 加入 .gitignore，新增 .example 模板
- 源代码添加 SPDX-License-Identifier: MIT 版权头
- 新增 LICENSE / CONTRIBUTING.md / SECURITY.md / AUTHORS.md / README.md
