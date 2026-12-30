/* -------------------------------------------------------------------------
 *  This file is part of the oGRAC project.
 * Copyright (c) 2024 Huawei Technologies Co.,Ltd.
 *
 * oGRAC is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *
 *          http://license.coscl.org.cn/MulanPSL2
 *
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 * -------------------------------------------------------------------------
 *
 * knl_graph_inline.c
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_inline.c
 *
 * -------------------------------------------------------------------------
 */
#include "knl_graph_inline.h"

#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdio.h>
#include <ctype.h>
#include <math.h>

/* hash_algo_version=1 matches kernel cm_hash_raw on the canonical byte string. */
#define GRAPH_HASH_INIT(len) (0x9E735650u + (len))
#define GRAPH_HASH_BATCH 12u
#define GRAPH_HASH_DIM 3u
#define GRAPH_HASH_WORD 4u

typedef union {
    uint8 bytes[4];
    uint32 value;
} graph_hash_endian_t;

typedef struct {
    uint32 dim[GRAPH_HASH_DIM];
} graph_hash_helper_t;

static uint32 graph_crol(uint32 value, uint32 n)
{
    return (value >> (32u - n)) | (value << n);
}

static void graph_hash_forward(graph_hash_helper_t *hs)
{
    hs->dim[0] = graph_crol(hs->dim[2], 2 + 2) ^ (hs->dim[0] - hs->dim[2]);
    hs->dim[2] += hs->dim[1];
    hs->dim[1] = graph_crol(hs->dim[0], 6 + 0) ^ (hs->dim[1] - hs->dim[0]);
    hs->dim[0] += hs->dim[2];
    hs->dim[2] = graph_crol(hs->dim[1], 7 + 1) ^ (hs->dim[2] - hs->dim[1]);
    hs->dim[1] += hs->dim[0];
    hs->dim[0] = graph_crol(hs->dim[2], 14 + 2) ^ (hs->dim[0] - hs->dim[2]);
    hs->dim[2] += hs->dim[1];
    hs->dim[1] = graph_crol(hs->dim[0], 19 + 0) ^ (hs->dim[1] - hs->dim[0]);
    hs->dim[0] += hs->dim[2];
    hs->dim[2] = graph_crol(hs->dim[1], 3 + 1) ^ (hs->dim[2] - hs->dim[1]);
    hs->dim[1] += hs->dim[0];
}

static void graph_hash_backward(graph_hash_helper_t *hs)
{
    hs->dim[2] = ((hs->dim[2] ^ hs->dim[1]) - graph_crol(hs->dim[1], 15 + 0 - 1));
    hs->dim[0] = ((hs->dim[0] ^ hs->dim[2]) - graph_crol(hs->dim[2], 12 + 1 - 2));
    hs->dim[1] = ((hs->dim[1] ^ hs->dim[0]) - graph_crol(hs->dim[0], 23 + 2 - 0));
    hs->dim[2] = ((hs->dim[2] ^ hs->dim[1]) - graph_crol(hs->dim[1], 17 + 0 - 1));
    hs->dim[0] = ((hs->dim[0] ^ hs->dim[2]) - graph_crol(hs->dim[2], 5 + 1 - 2));
    hs->dim[1] = ((hs->dim[1] ^ hs->dim[0]) - graph_crol(hs->dim[0], 12 + 2 - 0));
    hs->dim[2] = ((hs->dim[2] ^ hs->dim[1]) - graph_crol(hs->dim[1], 25 + 0 - 1));
}

static uint32 graph_hash_semi_le(const uint8 *key, uint32 len)
{
    graph_hash_endian_t e;

    e.value = 0;
    if (len == 1) {
        e.bytes[0] = key[0];
    } else if (len == 2) {
        e.bytes[0] = key[0];
        e.bytes[1] = key[1];
    } else {
        e.bytes[0] = key[0];
        e.bytes[1] = key[1];
        e.bytes[2] = key[2];
    }
    return e.value;
}

static uint32 graph_hash_raw_le(const uint8 *key, uint32 len)
{
    graph_hash_helper_t hs;
    graph_hash_endian_t e;
    uint32 init_val = GRAPH_HASH_INIT(len);
    uint32 left = len;
    uint32 i;

    hs.dim[0] = init_val;
    hs.dim[1] = init_val;
    hs.dim[2] = init_val;
    if (((uint64)(unsigned long)key % 4u) == 0) {
        while (left >= GRAPH_HASH_BATCH) {
            const graph_hash_endian_t *words = (const graph_hash_endian_t *)key;
            hs.dim[0] += words[0].value;
            hs.dim[1] += words[1].value;
            hs.dim[2] += words[2].value;
            graph_hash_forward(&hs);
            key += GRAPH_HASH_BATCH;
            left -= GRAPH_HASH_BATCH;
        }
        i = 0;
        while (left >= GRAPH_HASH_WORD) {
            const graph_hash_endian_t *word = (const graph_hash_endian_t *)key;
            hs.dim[i] += word->value;
            key += GRAPH_HASH_WORD;
            left -= GRAPH_HASH_WORD;
            i++;
        }
        if (left != 0) {
            uint32 eval = graph_hash_semi_le(key, left);
            if (i >= GRAPH_HASH_DIM - 1u) {
                eval <<= 8;
            }
            hs.dim[i] += eval;
        }
    } else {
        while (left >= GRAPH_HASH_BATCH) {
            e.bytes[0] = key[0];
            e.bytes[1] = key[1];
            e.bytes[2] = key[2];
            e.bytes[3] = key[3];
            hs.dim[0] += e.value;
            key += 4;
            e.bytes[0] = key[0];
            e.bytes[1] = key[1];
            e.bytes[2] = key[2];
            e.bytes[3] = key[3];
            hs.dim[1] += e.value;
            key += 4;
            e.bytes[0] = key[0];
            e.bytes[1] = key[1];
            e.bytes[2] = key[2];
            e.bytes[3] = key[3];
            hs.dim[2] += e.value;
            key += 4;
            graph_hash_forward(&hs);
            left -= GRAPH_HASH_BATCH;
        }
        i = 0;
        while (left >= GRAPH_HASH_WORD) {
            e.bytes[0] = key[0];
            e.bytes[1] = key[1];
            e.bytes[2] = key[2];
            e.bytes[3] = key[3];
            hs.dim[i] += e.value;
            key += GRAPH_HASH_WORD;
            left -= GRAPH_HASH_WORD;
            i++;
        }
        if (left != 0) {
            uint32 eval = graph_hash_semi_le(key, left);
            if (i >= GRAPH_HASH_DIM - 1u) {
                eval <<= 8;
            }
            hs.dim[i] += eval;
        }
    }
    graph_hash_backward(&hs);
    return hs.dim[2];
}

static void graph_put_le(uint8 *out, uint8 width, uint64 value)
{
    uint8 i;

    for (i = 0; i < width; i++) {
        out[i] = (uint8)((value >> (8u * i)) & 0xffu);
    }
}

static uint64 graph_get_le(const uint8 *in, uint8 width)
{
    uint64 value = 0;
    uint8 i;

    for (i = 0; i < width; i++) {
        value |= ((uint64)in[i]) << (8u * i);
    }
    return value;
}

uint8 graph_inline_width(uint8 target_type)
{
    switch (target_type) {
        case GRAPH_INLINE_INT8:
        case GRAPH_INLINE_UINT8:
            return 1;
        case GRAPH_INLINE_INT16:
        case GRAPH_INLINE_UINT16:
            return 2;
        case GRAPH_INLINE_INT32:
        case GRAPH_INLINE_UINT32:
        case GRAPH_INLINE_FP32:
        case GRAPH_INLINE_TIME32:
        case GRAPH_INLINE_HASH32:
            return 4;
        case GRAPH_INLINE_INT64:
        case GRAPH_INLINE_UINT64:
        case GRAPH_INLINE_FP64:
        case GRAPH_INLINE_TIME64:
            return 8;
        default:
            return 0;
    }
}

uint16 graph_inline_state_get(uint16 bitmap, uint8 ordinal)
{
    if (ordinal >= GRAPH_INLINE_PROJ_MAX) {
        return GRAPH_INLINE_STATE_RESERVED;
    }
    return (uint16)((bitmap >> (2u * ordinal)) & 0x3u);
}

uint16 graph_inline_state_set(uint16 bitmap, uint8 ordinal, uint16 state)
{
    uint16 mask;

    if (ordinal >= GRAPH_INLINE_PROJ_MAX) {
        return bitmap;
    }
    mask = (uint16)(0x3u << (2u * ordinal));
    bitmap = (uint16)(bitmap & (uint16)~mask);
    bitmap = (uint16)(bitmap | (uint16)((state & 0x3u) << (2u * ordinal)));
    return bitmap;
}

static int graph_int_range(uint8 target_type, int64 value, int64 *min_v, uint64 *max_u, int *is_unsigned)
{
    *is_unsigned = 0;
    switch (target_type) {
        case GRAPH_INLINE_INT8:
            *min_v = -128;
            *max_u = 127;
            return 1;
        case GRAPH_INLINE_UINT8:
            *is_unsigned = 1;
            *min_v = 0;
            *max_u = 255;
            return 1;
        case GRAPH_INLINE_INT16:
            *min_v = -32768;
            *max_u = 32767;
            return 1;
        case GRAPH_INLINE_UINT16:
            *is_unsigned = 1;
            *min_v = 0;
            *max_u = 65535;
            return 1;
        case GRAPH_INLINE_INT32:
        case GRAPH_INLINE_TIME32:
            *min_v = -2147483647LL - 1;
            *max_u = 2147483647u;
            return 1;
        case GRAPH_INLINE_UINT32:
        case GRAPH_INLINE_HASH32:
            *is_unsigned = 1;
            *min_v = 0;
            *max_u = 4294967295u;
            return 1;
        case GRAPH_INLINE_INT64:
        case GRAPH_INLINE_TIME64:
            *min_v = (-9223372036854775807LL - 1);
            *max_u = 9223372036854775807ULL;
            return 1;
        case GRAPH_INLINE_UINT64:
            *is_unsigned = 1;
            *min_v = 0;
            *max_u = 0xffffffffffffffffULL;
            return 1;
        default:
            return 0;
    }
}

status_t graph_inline_encode_int(uint8 target_type, int64 value, int64 base, uint8 overflow, uint8 *out,
    uint8 width, uint16 *state)
{
    int64 encoded;
    int64 min_v = 0;
    uint64 max_u = 0;
    int is_unsigned = 0;
    uint8 need;

    if (out == NULL || state == NULL) {
        return OG_ERROR;
    }
    need = graph_inline_width(target_type);
    if (need == 0 || width != need) {
        return OG_ERROR;
    }
    if (!graph_int_range(target_type, value, &min_v, &max_u, &is_unsigned)) {
        return OG_ERROR;
    }
    encoded = value - base;
    if (is_unsigned) {
        if (encoded < 0 || (uint64)encoded > max_u) {
            if (overflow == GRAPH_INLINE_OVERFLOW_WARNING) {
                memset(out, 0, width);
                *state = GRAPH_INLINE_STATE_INVALID;
                return OG_SUCCESS;
            }
            return OG_ERROR;
        }
        graph_put_le(out, width, (uint64)encoded);
    } else {
        if (encoded < min_v || (encoded > 0 && (uint64)encoded > max_u)) {
            if (overflow == GRAPH_INLINE_OVERFLOW_WARNING) {
                memset(out, 0, width);
                *state = GRAPH_INLINE_STATE_INVALID;
                return OG_SUCCESS;
            }
            return OG_ERROR;
        }
        graph_put_le(out, width, (uint64)encoded);
    }
    *state = GRAPH_INLINE_STATE_VALID;
    return OG_SUCCESS;
}

status_t graph_inline_encode_fp(uint8 target_type, double value, double base, uint8 overflow, uint8 *out,
    uint8 width, uint16 *state)
{
    double encoded;
    uint8 need;

    if (out == NULL || state == NULL) {
        return OG_ERROR;
    }
    need = graph_inline_width(target_type);
    if (need == 0 || width != need) {
        return OG_ERROR;
    }
    encoded = value - base;
    if (isnan(encoded) || isinf(encoded)) {
        if (overflow == GRAPH_INLINE_OVERFLOW_WARNING) {
            memset(out, 0, width);
            *state = GRAPH_INLINE_STATE_INVALID;
            return OG_SUCCESS;
        }
        return OG_ERROR;
    }
    if (target_type == GRAPH_INLINE_FP32) {
        float narrowed = (float)encoded;
        uint32 bits = 0;
        if (isinf(narrowed)) {
            if (overflow == GRAPH_INLINE_OVERFLOW_WARNING) {
                memset(out, 0, width);
                *state = GRAPH_INLINE_STATE_INVALID;
                return OG_SUCCESS;
            }
            return OG_ERROR;
        }
        memcpy(&bits, &narrowed, sizeof(bits));
        graph_put_le(out, 4, bits);
    } else if (target_type == GRAPH_INLINE_FP64) {
        uint64 bits = 0;
        memcpy(&bits, &encoded, sizeof(bits));
        graph_put_le(out, 8, bits);
    } else {
        return OG_ERROR;
    }
    *state = GRAPH_INLINE_STATE_VALID;
    return OG_SUCCESS;
}

status_t graph_inline_decode_int(uint8 target_type, const uint8 *in, uint8 width, int64 base, int64 *value)
{
    uint64 raw;
    int64 min_v = 0;
    uint64 max_u = 0;
    int is_unsigned = 0;
    int64 decoded;

    if (in == NULL || value == NULL || width != graph_inline_width(target_type)) {
        return OG_ERROR;
    }
    if (!graph_int_range(target_type, 0, &min_v, &max_u, &is_unsigned)) {
        return OG_ERROR;
    }
    raw = graph_get_le(in, width);
    if (is_unsigned) {
        decoded = (int64)raw;
    } else if (width == 1) {
        decoded = (int64)(int8)raw;
    } else if (width == 2) {
        decoded = (int64)(int16)raw;
    } else if (width == 4) {
        decoded = (int64)(int32)raw;
    } else {
        decoded = (int64)raw;
    }
    *value = decoded + base;
    return OG_SUCCESS;
}

status_t graph_inline_decode_fp(uint8 target_type, const uint8 *in, uint8 width, double base, double *value)
{
    if (in == NULL || value == NULL || width != graph_inline_width(target_type)) {
        return OG_ERROR;
    }
    if (target_type == GRAPH_INLINE_FP32) {
        uint32 bits = (uint32)graph_get_le(in, 4);
        float narrowed = 0;
        memcpy(&narrowed, &bits, sizeof(narrowed));
        *value = (double)narrowed + base;
        return OG_SUCCESS;
    }
    if (target_type == GRAPH_INLINE_FP64) {
        uint64 bits = graph_get_le(in, 8);
        double decoded = 0;
        memcpy(&decoded, &bits, sizeof(decoded));
        *value = decoded + base;
        return OG_SUCCESS;
    }
    return OG_ERROR;
}

static int graph_digit(char c)
{
    return c >= '0' && c <= '9';
}

status_t graph_inline_parse_time_us(const char *text, int64 *unix_us)
{
    int year = 0;
    int month = 0;
    int day = 0;
    int hour = 0;
    int minute = 0;
    int second = 0;
    int tz_sign = 1;
    int tz_hour = 0;
    int tz_min = 0;
    int frac = 0;
    int frac_digits = 0;
    const char *p = text;
    int64 days;
    int64 secs;
    int i;
    static const int mdays[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };

    if (text == NULL || unix_us == NULL) {
        return OG_ERROR;
    }
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (strncmp(p, "TIMESTAMP", 9) == 0) {
        p += 9;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
    }
    if (*p == '\'') {
        p++;
    }
    if (!graph_digit(p[0]) || !graph_digit(p[1]) || !graph_digit(p[2]) || !graph_digit(p[3]) || p[4] != '-') {
        return OG_ERROR;
    }
    year = (p[0] - '0') * 1000 + (p[1] - '0') * 100 + (p[2] - '0') * 10 + (p[3] - '0');
    p += 5;
    if (!graph_digit(p[0]) || !graph_digit(p[1]) || p[2] != '-') {
        return OG_ERROR;
    }
    month = (p[0] - '0') * 10 + (p[1] - '0');
    p += 3;
    if (!graph_digit(p[0]) || !graph_digit(p[1])) {
        return OG_ERROR;
    }
    day = (p[0] - '0') * 10 + (p[1] - '0');
    p += 2;
    if (*p == ' ' || *p == 'T') {
        p++;
        if (!graph_digit(p[0]) || !graph_digit(p[1]) || p[2] != ':') {
            return OG_ERROR;
        }
        hour = (p[0] - '0') * 10 + (p[1] - '0');
        p += 3;
        if (!graph_digit(p[0]) || !graph_digit(p[1]) || p[2] != ':') {
            return OG_ERROR;
        }
        minute = (p[0] - '0') * 10 + (p[1] - '0');
        p += 3;
        if (!graph_digit(p[0]) || !graph_digit(p[1])) {
            return OG_ERROR;
        }
        second = (p[0] - '0') * 10 + (p[1] - '0');
        p += 2;
        if (*p == '.') {
            p++;
            while (graph_digit(*p) && frac_digits < 6) {
                frac = frac * 10 + (*p - '0');
                frac_digits++;
                p++;
            }
            while (graph_digit(*p)) {
                p++;
            }
            while (frac_digits < 6) {
                frac *= 10;
                frac_digits++;
            }
        }
    }
    if (*p == '+' || *p == '-') {
        tz_sign = (*p == '-') ? -1 : 1;
        p++;
        if (!graph_digit(p[0]) || !graph_digit(p[1])) {
            return OG_ERROR;
        }
        tz_hour = (p[0] - '0') * 10 + (p[1] - '0');
        p += 2;
        if (*p == ':') {
            p++;
        }
        if (graph_digit(p[0]) && graph_digit(p[1])) {
            tz_min = (p[0] - '0') * 10 + (p[1] - '0');
            p += 2;
        }
    } else if (*p != '\0' && *p != '\'') {
        return OG_ERROR;
    }
    if (month < 1 || month > 12 || day < 1 || hour > 23 || minute > 59 || second > 60) {
        return OG_ERROR;
    }
    days = 0;
    if (year >= 1970) {
        for (i = 1970; i < year; i++) {
            days += ((i % 4 == 0 && i % 100 != 0) || (i % 400 == 0)) ? 366 : 365;
        }
    } else {
        for (i = year; i < 1970; i++) {
            days -= ((i % 4 == 0 && i % 100 != 0) || (i % 400 == 0)) ? 366 : 365;
        }
    }
    for (i = 1; i < month; i++) {
        days += mdays[i - 1];
        if (i == 2 && ((year % 4 == 0 && year % 100 != 0) || (year % 400 == 0))) {
            days += 1;
        }
    }
    days += day - 1;
    secs = days * 86400 + hour * 3600 + minute * 60 + second;
    secs -= (int64)tz_sign * (tz_hour * 3600 + tz_min * 60);
    *unix_us = secs * 1000000 + frac;
    return OG_SUCCESS;
}

static int64 graph_unit_scale(uint8 unit)
{
    if (unit == GRAPH_INLINE_UNIT_SECOND) {
        return 1000000;
    }
    if (unit == GRAPH_INLINE_UNIT_MILLISECOND) {
        return 1000;
    }
    if (unit == GRAPH_INLINE_UNIT_MICROSECOND) {
        return 1;
    }
    return 0;
}

status_t graph_inline_time_encode(uint8 target_type, int64 unix_us, int64 base_us, uint8 unit, uint8 overflow,
    uint8 *out, uint8 width, uint16 *state)
{
    int64 scale = graph_unit_scale(unit);
    int64 delta;

    if (scale == 0 || (target_type != GRAPH_INLINE_TIME32 && target_type != GRAPH_INLINE_TIME64)) {
        return OG_ERROR;
    }
    delta = (unix_us - base_us) / scale;
    return graph_inline_encode_int(target_type, delta, 0, overflow, out, width, state);
}

status_t graph_inline_time_decode(uint8 target_type, const uint8 *in, uint8 width, int64 base_us, uint8 unit,
    int64 *unix_us)
{
    int64 scale = graph_unit_scale(unit);
    int64 delta = 0;

    if (scale == 0 || unix_us == NULL) {
        return OG_ERROR;
    }
    if (graph_inline_decode_int(target_type, in, width, 0, &delta) != OG_SUCCESS) {
        return OG_ERROR;
    }
    *unix_us = base_us + delta * scale;
    return OG_SUCCESS;
}

uint32 graph_hash32_bytes(const uint8 *key, uint32 len)
{
    if (key == NULL) {
        return 0;
    }
    return graph_hash_raw_le(key, len);
}

status_t graph_hash32_append(uint8 *buf, uint32 cap, uint32 *used, uint8 type_tag, bool32 is_null,
    const uint8 *bytes, uint32 len)
{
    if (buf == NULL || used == NULL) {
        return OG_ERROR;
    }
    if (*used + 6u + (is_null ? 0 : len) > cap) {
        return OG_ERROR;
    }
    buf[(*used)++] = type_tag;
    buf[(*used)++] = is_null ? 1 : 0;
    buf[(*used)++] = (uint8)(len & 0xffu);
    buf[(*used)++] = (uint8)((len >> 8) & 0xffu);
    buf[(*used)++] = (uint8)((len >> 16) & 0xffu);
    buf[(*used)++] = (uint8)((len >> 24) & 0xffu);
    if (!is_null && bytes != NULL && len > 0) {
        memcpy(buf + *used, bytes, len);
        *used += len;
    }
    return OG_SUCCESS;
}

uint8 graph_inline_payload_bytes(uint16 encoded_width)
{
    if (encoded_width == 0) {
        return 0;
    }
    if (encoded_width <= 6) {
        return 8;
    }
    if (encoded_width <= 14) {
        return 16;
    }
    return 0;
}

uint8 graph_inline_entry_format(uint8 payload_bytes)
{
    if (payload_bytes == 0) {
        return 0;
    }
    if (payload_bytes == 8) {
        return 1;
    }
    if (payload_bytes == 16) {
        return 2;
    }
    return 0xff;
}

uint16 graph_inline_edge_slot_size(uint16 encoded_width)
{
    if (encoded_width == 0) {
        return 40;
    }
    if (encoded_width <= 8) {
        return 48;
    }
    if (encoded_width <= 16) {
        return 56;
    }
    if (encoded_width <= 24) {
        return 64;
    }
    return 0;
}

uint16 graph_inline_sum_width(const graph_inline_proj_t *proj, uint8 count)
{
    uint16 sum = 0;
    uint8 i;

    if (proj == NULL) {
        return 0;
    }
    for (i = 0; i < count; i++) {
        sum = (uint16)(sum + proj[i].encoded_width);
    }
    return sum;
}

static void graph_norm_copy(char *dst, uint32 cap, const char *src)
{
    uint32 n = 0;

    if (dst == NULL || cap == 0) {
        return;
    }
    dst[0] = '\0';
    if (src == NULL) {
        return;
    }
    while (*src != '\0' && n + 1 < cap) {
        char c = *src++;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            continue;
        }
        if (c >= 'A' && c <= 'Z') {
            c = (char)(c + 32);
        }
        dst[n++] = c;
    }
    dst[n] = '\0';
}

bool32 graph_inline_expr_match(const graph_inline_proj_t *proj, const char *query_expr)
{
    char left[256];
    char right[256];

    if (proj == NULL || query_expr == NULL) {
        return OG_FALSE;
    }
    graph_norm_copy(right, sizeof(right), query_expr);
    if (proj->is_direct) {
        graph_norm_copy(left, sizeof(left), proj->property_name);
        if (strcmp(left, right) == 0) {
            return OG_TRUE;
        }
    }
    graph_norm_copy(left, sizeof(left), proj->expression_text);
    return strcmp(left, right) == 0 ? OG_TRUE : OG_FALSE;
}

static int graph_inline_ident_char(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}

static const char *graph_inline_skip_ws(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
        p++;
    }
    return p;
}

void graph_inline_alias_from_expr(const char *expr, char *name, uint32 cap)
{
    const char *as = NULL;
    const char *p;
    const char *start;
    uint32 n = 0;

    if (name == NULL || cap == 0) {
        return;
    }
    name[0] = '\0';
    if (expr == NULL) {
        return;
    }
    for (p = expr; p[0] != '\0'; p++) {
        if ((p[0] == 'A' || p[0] == 'a') && (p[1] == 'S' || p[1] == 's') &&
            (p == expr || p[-1] == ' ' || p[-1] == '\t' || p[-1] == '\n' || p[-1] == '\r') &&
            (p[2] == ' ' || p[2] == '\t' || p[2] == '\n' || p[2] == '\r')) {
            as = p + 2;
        }
    }
    if (as != NULL) {
        start = graph_inline_skip_ws(as);
        p = start;
        while (graph_inline_ident_char(*p)) {
            p++;
        }
        if (p != start && *graph_inline_skip_ws(p) == '\0') {
            while (start < p && n + 1 < cap) {
                name[n++] = *start++;
            }
            name[n] = '\0';
            return;
        }
    }
    p = graph_inline_skip_ws(expr);
    if ((p[0] == 'H' || p[0] == 'h') && strncasecmp(p, "HASH32_VERIFY", 13) == 0 &&
        !graph_inline_ident_char(p[13])) {
        snprintf(name, cap, "%s", "HASH32_VERIFY");
        return;
    }
    if ((p[0] == 'C' || p[0] == 'c') && strncasecmp(p, "CAST", 4) == 0) {
        p = graph_inline_skip_ws(p + 4);
        if (*p == '(') {
            p = graph_inline_skip_ws(p + 1);
            start = p;
            while (graph_inline_ident_char(*p)) {
                p++;
            }
            while (start < p && n + 1 < cap) {
                name[n++] = *start++;
            }
            name[n] = '\0';
            return;
        }
    }
    p = graph_inline_skip_ws(expr);
    while (*p != '\0' && n + 1 < cap) {
        name[n++] = *p++;
    }
    while (n > 0 && (name[n - 1] == ' ' || name[n - 1] == '\t' || name[n - 1] == '\n' || name[n - 1] == '\r')) {
        n--;
    }
    name[n] = '\0';
}

bool32 graph_inline_base_forbidden(const char *text)
{
    char norm[128];

    graph_norm_copy(norm, sizeof(norm), text);
    if (strcmp(norm, "graph_epoch") == 0 || strcmp(norm, "now()") == 0 || strcmp(norm, "current_time") == 0 ||
        strcmp(norm, "current_timestamp") == 0) {
        return OG_TRUE;
    }
    return OG_FALSE;
}

status_t graph_inline_pack_values(const graph_inline_proj_t *proj, uint8 count, const uint8 *states,
    const uint8 *values, uint8 *out, uint16 out_cap, uint16 *written)
{
    uint16 at = 0;
    uint8 i;

    if (proj == NULL || out == NULL || written == NULL || states == NULL || values == NULL) {
        return OG_ERROR;
    }
    if (graph_inline_sum_width(proj, count) > out_cap) {
        return OG_ERROR;
    }
    memset(out, 0, out_cap);
    for (i = 0; i < count; i++) {
        if (states[i] == GRAPH_INLINE_STATE_VALID) {
            memcpy(out + at, values + (uint32)i * GRAPH_INLINE_VALUE_MAX, proj[i].encoded_width);
        }
        at = (uint16)(at + proj[i].encoded_width);
    }
    *written = at;
    return OG_SUCCESS;
}

status_t graph_inline_unpack_value(const graph_inline_proj_t *proj, uint8 count, uint8 ordinal, uint16 bitmap,
    const uint8 *packed, uint16 packed_len, uint8 *out, uint8 width, uint16 *state)
{
    uint16 at = 0;
    uint8 i;

    if (proj == NULL || packed == NULL || out == NULL || state == NULL || ordinal >= count) {
        return OG_ERROR;
    }
    *state = graph_inline_state_get(bitmap, ordinal);
    for (i = 0; i < ordinal; i++) {
        at = (uint16)(at + proj[i].encoded_width);
    }
    if ((uint32)at + proj[ordinal].encoded_width > packed_len || width < proj[ordinal].encoded_width) {
        return OG_ERROR;
    }
    memcpy(out, packed + at, proj[ordinal].encoded_width);
    return OG_SUCCESS;
}
