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
 * knl_graph_inline.h
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_inline.h
 *
 * -------------------------------------------------------------------------
 */
#ifndef __KNL_GRAPH_INLINE_H__
#define __KNL_GRAPH_INLINE_H__

#include "cm_defs.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GRAPH_INLINE_INT8 1u
#define GRAPH_INLINE_UINT8 2u
#define GRAPH_INLINE_INT16 3u
#define GRAPH_INLINE_UINT16 4u
#define GRAPH_INLINE_INT32 5u
#define GRAPH_INLINE_UINT32 6u
#define GRAPH_INLINE_INT64 7u
#define GRAPH_INLINE_UINT64 8u
#define GRAPH_INLINE_FP32 9u
#define GRAPH_INLINE_FP64 10u
#define GRAPH_INLINE_TIME32 11u
#define GRAPH_INLINE_TIME64 12u
#define GRAPH_INLINE_HASH32 13u

#define GRAPH_INLINE_STATE_NULL 0u
#define GRAPH_INLINE_STATE_VALID 1u
#define GRAPH_INLINE_STATE_INVALID 2u
#define GRAPH_INLINE_STATE_RESERVED 3u

#define GRAPH_INLINE_OVERFLOW_REJECT 1u
#define GRAPH_INLINE_OVERFLOW_WARNING 2u

#define GRAPH_INLINE_UNIT_NONE 0u
#define GRAPH_INLINE_UNIT_SECOND 1u
#define GRAPH_INLINE_UNIT_MILLISECOND 2u
#define GRAPH_INLINE_UNIT_MICROSECOND 3u

#define GRAPH_INLINE_BASE_NONE 0u
#define GRAPH_INLINE_BASE_INT 1u
#define GRAPH_INLINE_BASE_TIME 2u

#define GRAPH_INLINE_DIR_VERTEX 1u
#define GRAPH_INLINE_DIR_EDGE 2u
#define GRAPH_INLINE_DIR_OUT 3u
#define GRAPH_INLINE_DIR_IN 4u

#define GRAPH_INLINE_PROJ_MAX 8u
#define GRAPH_INLINE_VALUE_MAX 24u
#define GRAPH_HASH_ALGO_V1 1u

typedef struct st_graph_inline_proj {
    uint8 ordinal;
    uint8 target_type;
    uint8 encoded_width;
    uint8 overflow;
    uint8 unit;
    uint8 base_kind;
    uint8 is_direct;
    uint8 reserved;
    int64 base_int;
    int64 base_time_us;
    char property_name[64];
    char expression_text[256];
} graph_inline_proj_t;

uint8 graph_inline_width(uint8 target_type);
uint16 graph_inline_state_get(uint16 bitmap, uint8 ordinal);
uint16 graph_inline_state_set(uint16 bitmap, uint8 ordinal, uint16 state);
status_t graph_inline_encode_int(uint8 target_type, int64 value, int64 base, uint8 overflow, uint8 *out,
    uint8 width, uint16 *state);
status_t graph_inline_encode_fp(uint8 target_type, double value, double base, uint8 overflow, uint8 *out,
    uint8 width, uint16 *state);
status_t graph_inline_decode_int(uint8 target_type, const uint8 *in, uint8 width, int64 base, int64 *value);
status_t graph_inline_decode_fp(uint8 target_type, const uint8 *in, uint8 width, double base, double *value);
status_t graph_inline_parse_time_us(const char *text, int64 *unix_us);
status_t graph_inline_time_encode(uint8 target_type, int64 unix_us, int64 base_us, uint8 unit, uint8 overflow,
    uint8 *out, uint8 width, uint16 *state);
status_t graph_inline_time_decode(uint8 target_type, const uint8 *in, uint8 width, int64 base_us, uint8 unit,
    int64 *unix_us);
uint32 graph_hash32_bytes(const uint8 *key, uint32 len);
status_t graph_hash32_append(uint8 *buf, uint32 cap, uint32 *used, uint8 type_tag, bool32 is_null,
    const uint8 *bytes, uint32 len);
uint8 graph_inline_payload_bytes(uint16 encoded_width);
uint8 graph_inline_entry_format(uint8 payload_bytes);
uint16 graph_inline_edge_slot_size(uint16 encoded_width);
uint16 graph_inline_sum_width(const graph_inline_proj_t *proj, uint8 count);
bool32 graph_inline_expr_match(const graph_inline_proj_t *proj, const char *query_expr);
void graph_inline_alias_from_expr(const char *expr, char *name, uint32 cap);
bool32 graph_inline_base_forbidden(const char *text);
status_t graph_inline_pack_values(const graph_inline_proj_t *proj, uint8 count, const uint8 *states,
    const uint8 *values, uint8 *out, uint16 out_cap, uint16 *written);
status_t graph_inline_unpack_value(const graph_inline_proj_t *proj, uint8 count, uint8 ordinal, uint16 bitmap,
    const uint8 *packed, uint16 packed_len, uint8 *out, uint8 width, uint16 *state);

#ifdef __cplusplus
}
#endif

#endif
