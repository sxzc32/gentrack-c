# Contributing to GenTrack Server

## 开发环境

```bash
sudo apt install -y build-essential libmicrohttpd-dev libwebsockets-dev \
  libpq-dev libhiredis-dev libmosquitto-dev libcjson-dev
make all
```

## 提交流程

1. Fork → 分支 `feat/xxx` / `fix/xxx`
2. 本地编译零 warning（`-Wall -Wextra`）
3. 提交 → 创建 PR

## 代码规范

- C11 标准，`-Wall -Wextra` 零 warning
- 缩进 **4 空格**，大括号同行
- 函数 `snake_case`，全局变量 `g_` 前缀
- 文件顶部加版权头：

```c
/*
 * SPDX-License-Identifier: MIT
 *
 * 文件说明（1-2 行）
 */
```

## Commit Message

```
feat: 新增 xxx 功能
fix: 修复 xxx 问题
docs: 更新 xxx 文档
refactor: 重构 xxx
perf: xxx 提速
chore: 构建/配置调整
```

## 禁止事项

- 不要提交 `etc/*.cfg` 中的真实账号密码（用 `.example` 模板）
- 不要在代码中硬编码内网 IP / 端口
- 不要删除现有 `.gitignore`
