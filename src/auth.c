/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 sxzc (xzc@example.com)
 */

/* auth.c —— 密码哈希与 token 管理 */

#include "auth.h"

#include <openssl/sha.h>
#include <openssl/hmac.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* 静态盐与密钥（演示用，生产环境应放配置或密钥管理服务） */
static const char *SALT = "gentrack_2024_salt";
static const char *HMAC_KEY = "gentrack_hmac_secret_key";

static void hex(const unsigned char *in, int n, char *out)
{
    static const char *H = "0123456789abcdef";
    for (int i = 0; i < n; i++) {
        out[2*i]   = H[(in[i] >> 4) & 0xF];
        out[2*i+1] = H[in[i] & 0xF];
    }
    out[2*n] = '\0';
}

char *auth_hash_password(const char *password)
{
    if (!password) password = "";
    char *salted = malloc(strlen(password) + strlen(SALT) + 1);
    sprintf(salted, "%s%s", password, SALT);

    unsigned char md[SHA256_DIGEST_LENGTH];
    SHA256((unsigned char *)salted, strlen(salted), md);
    free(salted);

    char *out = malloc(65);
    hex(md, SHA256_DIGEST_LENGTH, out);
    return out;
}

int auth_check_password(const char *password, const char *hash)
{
    if (!password || !hash) return -1;
    char *h = auth_hash_password(password);
    int ok = (strcmp(h, hash) == 0) ? 0 : -1;
    free(h);
    return ok;
}

/* base64 编码（标准字母表），caller 释放 */
static char *b64encode(const unsigned char *in, int len)
{
    static const char *B = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int olen = ((len + 2) / 3) * 4 + 1;
    char *out = malloc(olen);
    int o = 0;
    for (int i = 0; i < len; i += 3) {
        unsigned int v = (unsigned int)in[i] << 16;
        if (i+1 < len) v |= (unsigned int)in[i+1] << 8;
        if (i+2 < len) v |= (unsigned int)in[i+2];
        out[o++] = B[(v >> 18) & 0x3F];
        out[o++] = B[(v >> 12) & 0x3F];
        out[o++] = (i+1 < len) ? B[(v >> 6) & 0x3F] : '=';
        out[o++] = (i+2 < len) ? B[v & 0x3F] : '=';
    }
    out[o] = '\0';
    return out;
}

char *auth_make_token(int user_id)
{
    /* 载荷: "uid:expire" */
    long expire = (long)time(NULL) + 86400;  /* 1 天有效期 */
    char payload[64];
    int plen = snprintf(payload, sizeof(payload), "%d:%ld", user_id, expire);

    unsigned char mac[EVP_MAX_MD_SIZE];
    unsigned int maclen = 0;
    HMAC(EVP_sha256(),
         (const unsigned char *)HMAC_KEY, strlen(HMAC_KEY),
         (unsigned char *)payload, plen,
         mac, &maclen);

    char *b64_payload = b64encode((unsigned char *)payload, plen);
    char *b64_mac     = b64encode(mac, maclen);
    char *token = malloc(strlen(b64_payload) + strlen(b64_mac) + 2);
    sprintf(token, "%s.%s", b64_payload, b64_mac);
    free(b64_payload);
    free(b64_mac);
    return token;
}

/* base64 解码，返回字节数（不含结尾 \0），失败返回 -1。
 * inlen 指定输入长度；遇到 '=' 或非 base64 字符停止。 */
static int b64decode(const char *in, int inlen, unsigned char *out, int outmax)
{
    static const int8_t T[256] = {
        ['A']=0,['B']=1,['C']=2,['D']=3,['E']=4,['F']=5,['G']=6,['H']=7,
        ['I']=8,['J']=9,['K']=10,['L']=11,['M']=12,['N']=13,['O']=14,['P']=15,
        ['Q']=16,['R']=17,['S']=18,['T']=19,['U']=20,['V']=21,['W']=22,['X']=23,
        ['Y']=24,['Z']=25,
        ['a']=26,['b']=27,['c']=28,['d']=29,['e']=30,['f']=31,['g']=32,['h']=33,
        ['i']=34,['j']=35,['k']=36,['l']=37,['m']=38,['n']=39,['o']=40,['p']=41,
        ['q']=42,['r']=43,['s']=44,['t']=45,['u']=46,['v']=47,['w']=48,['x']=49,
        ['y']=50,['z']=51,
        ['0']=52,['1']=53,['2']=54,['3']=55,['4']=56,['5']=57,['6']=58,['7']=59,
        ['8']=60,['9']=61,['+']=62,['/']=63
    };
    int len = 0;
    int val = 0, bits = 0;
    for (int i = 0; i < inlen && in[i]; i++) {
        char c = in[i];
        if (c == '=') break;
        if (c == '\n' || c == '\r' || c == ' ') continue;
        int d = T[(unsigned char)c];
        if (d == 0 && c != 'A') break;  /* 非法字符（未在表中），停止 */
        val = (val << 6) | d;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (len >= outmax) return -1;
            out[len++] = (val >> bits) & 0xFF;
        }
    }
    return len;
}

int auth_verify_token(const char *token)
{
    if (!token) return -1;
    const char *dot = strchr(token, '.');
    if (!dot) return -1;

    unsigned char payload[128];
    int plen = b64decode(token, (int)(dot - token), payload, sizeof(payload) - 1);
    if (plen < 0) return -1;
    payload[plen] = '\0';

    unsigned char mac[64];
    int maclen = b64decode(dot + 1, (int)strlen(dot + 1), mac, sizeof(mac));
    if (maclen < 0) return -1;

    unsigned char expect[EVP_MAX_MD_SIZE];
    unsigned int explen = 0;
    HMAC(EVP_sha256(),
         (const unsigned char *)HMAC_KEY, strlen(HMAC_KEY),
         payload, plen, expect, &explen);

    if (maclen != (int)explen || memcmp(mac, expect, explen) != 0) return -1;

    /* 解析 uid:expire */
    int uid = 0; long expire = 0;
    if (sscanf((char *)payload, "%d:%ld", &uid, &expire) != 2) return -1;
    if (expire < (long)time(NULL)) return -2;  /* 已过期 */
    return uid;
}
