# Security Policy

## 报告安全漏洞

如在 GenTrack 中发现安全漏洞（认证绕过、WebSocket 越权、路径穿越、SQL 注入、
敏感信息泄露等），请邮件报告：**xzc@example.com**（建议 PGP 加密）。

我们会在 72 小时内回复，修复后 7 天内发布安全公告。

## 已知风险与防护

| 风险 | 现状 | 缓解 |
|------|------|------|
| etc/*.cfg 泄露 | .gitignore 忽略，提供 .example | 生产环境变量注入 |
| 密码明文 | auth.c 使用加盐哈希（见源码） | 避免 MD5/SHA1，推荐 bcrypt |
| WebSocket 越权 | WS 连接需带 auth token | token 过期 2h，登录刷新 |
| MQTT 外部 ADSB 接入 | 默认 sub_topic 为空 | 防止自回环和外部污染 |

## 合规

- MIT License，无需额外授权
- 第三方许可证：libmicrohttpd (LGPL)、libwebsockets (MIT)、libpq (BSD)
