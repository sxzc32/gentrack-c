/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 sxzc (xzc@example.com)
 */

#ifndef GENTRACK_AUTH_H
#define GENTRACK_AUTH_H

/* 用户认证与 token 管理 */

/* 对密码做 SHA-256(明文 + 静态盐)，返回 64 字符十六进制字符串（caller 释放） */
char *auth_hash_password(const char *password);

/* 校验明文密码与已存储的哈希是否匹配 */
int  auth_check_password(const char *password, const char *hash);

/* 生成简单 token：base64(user_id | expire_ts | hmac)。
 * 注意：演示用，使用静态密钥；token 由 login 接口返回，前端放入 Authorization 头。 */
char *auth_make_token(int user_id);

/* 校验 token，返回 user_id（>0）成功；<=0 失败 */
int  auth_verify_token(const char *token);

#endif /* GENTRACK_AUTH_H */
