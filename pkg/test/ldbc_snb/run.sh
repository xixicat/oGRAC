#!/bin/sh
# Run every LDBC SNB Interactive v1 case in the reference implementation's test data.
set -eu
root=$(CDPATH= cd -- "$(dirname "$0")/../../.." && pwd)
data=${LDBC_SNB_DATA:-}
if [ -z "$data" ]; then
    cache=/tmp/ldbc-snb-interactive-v1
    if [ ! -d "$cache/cypher/test-data/vanilla" ]; then
        rm -rf "$cache"
        git clone --depth 1 --filter=blob:none --sparse \
            https://github.com/ldbc/ldbc_snb_interactive_v1_impls.git "$cache"
        git -C "$cache" sparse-checkout set cypher/test-data
    fi
    data=$cache/cypher/test-data
fi
lib=/tmp/libgraphid.so
stub=/tmp/graph-id-include
mkdir -p "$stub"
printf '%s\n' '#ifndef SECUREC_H' '#define SECUREC_H' '#endif' > "$stub/securec.h"
gcc -std=c99 -D_GNU_SOURCE -fPIC -shared \
    -I"$stub" -I"$root/pkg/src/kernel/graph" -I"$root/pkg/src/common" \
    -o "$lib" "$root/pkg/src/kernel/graph/knl_graph_id.c"
exec python3 "$root/pkg/test/ldbc_snb/snb_interactive.py" "$data" "$lib"
