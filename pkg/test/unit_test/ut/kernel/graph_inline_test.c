#include "knl_graph_inline.h"

#include <stdio.h>
#include <string.h>
#include <math.h>

static int fail(const char *msg)
{
    fprintf(stderr, "graph inline fail: %s\n", msg);
    return 1;
}

int main(void)
{
    uint8 buf[8];
    uint16 state = 0;
    int64 decoded = 0;
    double dval = 0;
    int64 t0 = 0;
    int64 t1 = 0;
    int64 back = 0;
    uint8 hash_a[64];
    uint8 hash_b[64];
    uint32 used_a = 0;
    uint32 used_b = 0;
    uint8 tag_int = 1;
    uint8 tag_str = 2;
    int64 n = 7;
    graph_inline_proj_t proj;
    graph_inline_proj_t clicked_edge[4];
    graph_inline_proj_t clicked_out[4];
    graph_inline_proj_t clicked_in[2];

    if (graph_inline_width(GRAPH_INLINE_INT8) != 1 || graph_inline_width(GRAPH_INLINE_FP64) != 8 ||
        graph_inline_width(GRAPH_INLINE_TIME32) != 4) {
        return fail("width");
    }
    if (graph_inline_encode_int(GRAPH_INLINE_INT8, -12, 0, GRAPH_INLINE_OVERFLOW_REJECT, buf, 1, &state) != 0 ||
        state != GRAPH_INLINE_STATE_VALID ||
        graph_inline_decode_int(GRAPH_INLINE_INT8, buf, 1, 0, &decoded) != 0 || decoded != -12) {
        return fail("int8");
    }
    if (graph_inline_encode_int(GRAPH_INLINE_UINT16, 400, 0, GRAPH_INLINE_OVERFLOW_REJECT, buf, 2, &state) != 0 ||
        graph_inline_decode_int(GRAPH_INLINE_UINT16, buf, 2, 0, &decoded) != 0 || decoded != 400) {
        return fail("uint16");
    }
    if (graph_inline_encode_int(GRAPH_INLINE_INT32, 100, 10, GRAPH_INLINE_OVERFLOW_REJECT, buf, 4, &state) != 0 ||
        graph_inline_decode_int(GRAPH_INLINE_INT32, buf, 4, 10, &decoded) != 0 || decoded != 100) {
        return fail("int32 base");
    }
    if (graph_inline_encode_int(GRAPH_INLINE_INT8, 200, 0, GRAPH_INLINE_OVERFLOW_REJECT, buf, 1, &state) == 0) {
        return fail("int8 reject");
    }
    if (graph_inline_encode_int(GRAPH_INLINE_INT8, 200, 0, GRAPH_INLINE_OVERFLOW_WARNING, buf, 1, &state) != 0 ||
        state != GRAPH_INLINE_STATE_INVALID) {
        return fail("int8 warning");
    }
    if (graph_inline_encode_fp(GRAPH_INLINE_FP32, 1.5, 0, GRAPH_INLINE_OVERFLOW_REJECT, buf, 4, &state) != 0 ||
        graph_inline_decode_fp(GRAPH_INLINE_FP32, buf, 4, 0, &dval) != 0 || fabs(dval - 1.5) > 0.0001) {
        return fail("fp32");
    }
    if (graph_inline_encode_fp(GRAPH_INLINE_FP64, 2.25, 0.25, GRAPH_INLINE_OVERFLOW_REJECT, buf, 8, &state) != 0 ||
        graph_inline_decode_fp(GRAPH_INLINE_FP64, buf, 8, 0.25, &dval) != 0 || fabs(dval - 2.25) > 0.0000001) {
        return fail("fp64");
    }
    if (graph_inline_parse_time_us("TIMESTAMP '1970-01-01 00:00:00+00:00'", &t0) != 0 || t0 != 0) {
        return fail("epoch");
    }
    if (graph_inline_parse_time_us("1900-01-01 00:00:00+00:00", &back) != 0 || back != -2208988800000000LL) {
        return fail("1900 parse");
    }
    if (graph_inline_parse_time_us("1969-12-31 00:00:00+00:00", &back) != 0 || back != -86400000000LL) {
        return fail("1969 parse");
    }
    if (graph_inline_parse_time_us("2026-01-01 00:00:00+00:00", &t1) != 0) {
        return fail("2026 parse");
    }
    if (graph_inline_time_encode(GRAPH_INLINE_TIME64, t1, t0, GRAPH_INLINE_UNIT_MICROSECOND,
            GRAPH_INLINE_OVERFLOW_REJECT, buf, 8, &state) != 0 ||
        graph_inline_time_decode(GRAPH_INLINE_TIME64, buf, 8, t0, GRAPH_INLINE_UNIT_MICROSECOND, &back) != 0 ||
        back != t1) {
        return fail("time64");
    }
    if (graph_inline_time_encode(GRAPH_INLINE_TIME32, t1, t0, GRAPH_INLINE_UNIT_SECOND, GRAPH_INLINE_OVERFLOW_REJECT,
            buf, 4, &state) != 0 ||
        graph_inline_time_decode(GRAPH_INLINE_TIME32, buf, 4, t0, GRAPH_INLINE_UNIT_SECOND, &back) != 0 ||
        back != t1) {
        return fail("time32 second");
    }
    if (graph_inline_time_encode(GRAPH_INLINE_TIME32, t0 - 3000000000LL * 1000000LL, t1, GRAPH_INLINE_UNIT_SECOND,
            GRAPH_INLINE_OVERFLOW_WARNING, buf, 4, &state) != 0 ||
        state != GRAPH_INLINE_STATE_INVALID) {
        return fail("time32 warning");
    }
    if (!graph_inline_base_forbidden("now()") || !graph_inline_base_forbidden("GRAPH_EPOCH") ||
        graph_inline_base_forbidden("TIMESTAMP '2026-01-01 00:00:00+00:00'")) {
        return fail("base");
    }
    if (graph_inline_state_get(graph_inline_state_set(0, 0, GRAPH_INLINE_STATE_VALID), 0) != GRAPH_INLINE_STATE_VALID ||
        graph_inline_state_get(graph_inline_state_set(0, 1, GRAPH_INLINE_STATE_INVALID), 1) !=
            GRAPH_INLINE_STATE_INVALID ||
        graph_inline_state_get(0, 2) != GRAPH_INLINE_STATE_NULL) {
        return fail("state");
    }
    memset(hash_a, 0, sizeof(hash_a));
    memset(hash_b, 0, sizeof(hash_b));
    if (graph_hash32_append(hash_a, sizeof(hash_a), &used_a, tag_int, 0, (uint8 *)&n, sizeof(n)) != 0 ||
        graph_hash32_append(hash_a, sizeof(hash_a), &used_a, tag_str, 1, NULL, 0) != 0) {
        return fail("hash append");
    }
    n = 8;
    if (graph_hash32_append(hash_b, sizeof(hash_b), &used_b, tag_int, 0, (uint8 *)&n, sizeof(n)) != 0 ||
        graph_hash32_append(hash_b, sizeof(hash_b), &used_b, tag_str, 1, NULL, 0) != 0) {
        return fail("hash append b");
    }
    if (graph_hash32_bytes(hash_a, used_a) == graph_hash32_bytes(hash_b, used_b)) {
        return fail("hash value");
    }
    used_b = 0;
    n = 7;
    if (graph_hash32_append(hash_b, sizeof(hash_b), &used_b, tag_str, 1, NULL, 0) != 0 ||
        graph_hash32_append(hash_b, sizeof(hash_b), &used_b, tag_int, 0, (uint8 *)&n, sizeof(n)) != 0) {
        return fail("hash order");
    }
    if (graph_hash32_bytes(hash_a, used_a) == graph_hash32_bytes(hash_b, used_b)) {
        return fail("hash order differs");
    }
    memset(&proj, 0, sizeof(proj));
    proj.is_direct = 1;
    memcpy(proj.property_name, "timestamp", 10);
    memcpy(proj.expression_text, "timestamp", 10);
    if (!graph_inline_expr_match(&proj, "timestamp") || graph_inline_expr_match(&proj, "timestamp+1")) {
        return fail("expr match");
    }
    {
        char alias[64];
        const char *cast_alias =
            "CAST(timestamp AS INLINE_TIME32 WITH (\n"
            "BASE = TIMESTAMP '2026-01-01 00:00:00+00:00',\n"
            "UNIT = SECOND,\n"
            "OVERFLOW = WARNING\n"
            ")) AS timestamp";
        alias[0] = '\0';
        graph_inline_alias_from_expr(cast_alias, alias, sizeof(alias));
        if (strcmp(alias, "timestamp") != 0) {
            return fail("cast alias");
        }
        alias[0] = '\0';
        graph_inline_alias_from_expr("CAST(weight AS INLINE_FP32 WITH (OVERFLOW = REJECT)) AS weight",
            alias, sizeof(alias));
        if (strcmp(alias, "weight") != 0) {
            return fail("weight alias");
        }
        alias[0] = '\0';
        graph_inline_alias_from_expr("HASH32_VERIFY(timestamp, weight)", alias, sizeof(alias));
        if (strcmp(alias, "HASH32_VERIFY") != 0) {
            return fail("hash alias");
        }
    }
    memset(clicked_edge, 0, sizeof(clicked_edge));
    clicked_edge[0].encoded_width = 8;
    clicked_edge[1].encoded_width = 4;
    clicked_edge[2].encoded_width = 2;
    clicked_edge[3].encoded_width = 2;
    memset(clicked_out, 0, sizeof(clicked_out));
    clicked_out[0].encoded_width = 4;
    clicked_out[1].encoded_width = 4;
    clicked_out[2].encoded_width = 1;
    clicked_out[3].encoded_width = 1;
    memset(clicked_in, 0, sizeof(clicked_in));
    clicked_in[0].encoded_width = 4;
    clicked_in[1].encoded_width = 1;
    if (graph_inline_sum_width(clicked_edge, 4) != 16 || graph_inline_edge_slot_size(16) != 56) {
        return fail("clicked edge slot");
    }
    if (graph_inline_payload_bytes(graph_inline_sum_width(clicked_out, 4)) != 16 ||
        graph_inline_entry_format(16) != 2) {
        return fail("clicked out");
    }
    if (graph_inline_payload_bytes(graph_inline_sum_width(clicked_in, 2)) != 8 ||
        graph_inline_entry_format(8) != 1) {
        return fail("clicked in");
    }
    printf("graph inline ok\n");
    return 0;
}
