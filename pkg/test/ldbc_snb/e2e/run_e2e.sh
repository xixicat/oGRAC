#!/bin/sh
set -eu
root=$(CDPATH= cd -- "$(dirname "$0")/../../../.." && pwd)
data=${LDBC_SNB_DATA:-/tmp/ldbc-snb-interactive-v1/cypher/test-data}
queries=${LDBC_SNB_QUERIES:-/tmp/ldbc-snb-interactive-v1/cypher/queries}
golden=${LDBC_SNB_GOLDEN:-$root/pkg/test/ldbc_snb/golden}
graph=${LDBC_SNB_GRAPH:-g_m12}
out=/tmp/ldbc-m12
inc="-I$root/pkg/src/driver/ogconn -I$root/pkg/src/common -I$root/pkg/src -I$root/platform/huawei_security/include"
lib="-L$root/output/lib -logclient -logcommon -Wl,-rpath,$root/output/lib"

mkdir -p "$out"
gcc -std=c99 -D_GNU_SOURCE -Wall -Wextra -Werror $inc \
    -o "$out/snb_load" \
    "$root/pkg/test/ldbc_snb/e2e/snb_conn.c" \
    "$root/pkg/test/ldbc_snb/e2e/snb_load.c" \
    $lib
gcc -std=c99 -D_GNU_SOURCE -Wall -Wextra -Werror $inc \
    -o "$out/snb_run" \
    "$root/pkg/test/ldbc_snb/e2e/snb_conn.c" \
    "$root/pkg/test/ldbc_snb/e2e/snb_run.c" \
    $lib

echo "compiled loader and runner"
echo "run schema with ogsql, then:"
echo "  $out/snb_load $data $graph"
echo "  $out/snb_run --phase initial --data $data --golden $golden --queries $queries --graph $graph"
echo "  $out/snb_run --phase updates --data $data --queries $queries --graph $graph"
echo "  $out/snb_run --phase updated --data $data --golden $golden --queries $queries --graph $graph"
