#!/usr/bin/env python3
"""Check the 14 SYS_GRAPH catalog tables against the design ids."""

import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[5]

TABLES = [
    ("SYS_GRAPH", 1048, ("GRAPH_ID",), ("NAME",)),
    ("SYS_GRAPH_PLACEMENT", 1049, ("GRAPH_ID", "VP_START"), ()),
    ("SYS_GRAPH_SEGMENT", 1050, ("GRAPH_ID", "VIRTUAL_PARTITION_ID", "SEGMENT_KIND"), ()),
    ("SYS_GRAPH_ID_NAMESPACE", 1051, ("GRAPH_ID", "NAMESPACE_ID"), ("GRAPH_ID", "NAME")),
    ("SYS_GRAPH_VERTEX_TYPE", 1052, ("GRAPH_ID", "VERTEX_TYPE_ID"), ("GRAPH_ID", "NAME")),
    ("SYS_GRAPH_PARTITION_KEY", 1053, ("GRAPH_ID", "VERTEX_TYPE_ID", "KEY_ORDINAL"), ()),
    ("SYS_GRAPH_EDGE_TYPE", 1054, ("GRAPH_ID", "EDGE_TYPE_ID"),
     ("GRAPH_ID", "NAME", "SRC_VERTEX_TYPE_ID", "DST_VERTEX_TYPE_ID")),
    ("SYS_GRAPH_LABEL", 1055, ("GRAPH_ID", "LABEL_ID"), ("GRAPH_ID", "NAME")),
    ("SYS_GRAPH_PROPERTY", 1056, ("GRAPH_ID", "PROPERTY_ID"), ()),
    ("SYS_GRAPH_SCHEMA_LAYOUT", 1057, ("GRAPH_ID", "SCHEMA_LAYOUT_ID"), ()),
    ("SYS_GRAPH_INLINE_PROJ", 1058, ("GRAPH_ID", "SCHEMA_LAYOUT_ID", "DIRECTION", "ORDINAL"), ()),
    ("SYS_GRAPH_LABEL_SET", 1059, ("GRAPH_ID", "LABEL_SET_ID"), ()),
    ("SYS_GRAPH_LABEL_SET_MEMBER", 1060, ("GRAPH_ID", "LABEL_SET_ID", "LABEL_ID"), ()),
    ("SYS_GRAPH_INDEX", 1061, ("GRAPH_ID", "INDEX_KIND"), ()),
]

ENUM = {
    "SYS_GRAPH": "SYS_GRAPH_ID",
    "SYS_GRAPH_PLACEMENT": "SYS_GRAPH_PLACEMENT_ID",
    "SYS_GRAPH_SEGMENT": "SYS_GRAPH_SEGMENT_ID",
    "SYS_GRAPH_ID_NAMESPACE": "SYS_GRAPH_ID_NAMESPACE_ID",
    "SYS_GRAPH_VERTEX_TYPE": "SYS_GRAPH_VERTEX_TYPE_ID",
    "SYS_GRAPH_PARTITION_KEY": "SYS_GRAPH_PARTITION_KEY_ID",
    "SYS_GRAPH_EDGE_TYPE": "SYS_GRAPH_EDGE_TYPE_ID",
    "SYS_GRAPH_LABEL": "SYS_GRAPH_LABEL_ID",
    "SYS_GRAPH_PROPERTY": "SYS_GRAPH_PROPERTY_ID",
    "SYS_GRAPH_SCHEMA_LAYOUT": "SYS_GRAPH_SCHEMA_LAYOUT_ID",
    "SYS_GRAPH_INLINE_PROJ": "SYS_GRAPH_INLINE_PROJ_ID",
    "SYS_GRAPH_LABEL_SET": "SYS_GRAPH_LABEL_SET_ID",
    "SYS_GRAPH_LABEL_SET_MEMBER": "SYS_GRAPH_LABEL_SET_MEMBER_ID",
    "SYS_GRAPH_INDEX": "SYS_GRAPH_INDEX_ID",
}

REQUIRED_COLUMNS = {
    "SYS_GRAPH": (
        "GRAPH_ID", "NAME", "DEFAULT_CONSISTENCY", "VIRTUAL_PARTITION_COUNT",
        "PLACEMENT_PARTITION_COUNT", "VERTEX_INLINE_SIZE", "VERTEX_SLOT_SIZE",
        "EID_LAYOUT", "MAP_FEATURES", "MAX_STALENESS_SCN", "SCHEMA_EPOCH",
        "TABLESPACE_ID", "STATUS", "CREATED_SCN",
    ),
    "SYS_GRAPH_PLACEMENT": (
        "GRAPH_ID", "VP_START", "VP_END", "PLACEMENT_ID", "PREFERRED_INSTANCE",
        "ROUTE_EPOCH", "STATE",
    ),
    "SYS_GRAPH_SEGMENT": (
        "GRAPH_ID", "VIRTUAL_PARTITION_ID", "SEGMENT_KIND", "SEGMENT_ID",
        "TABLESPACE_ID", "ENTRY_FILE", "ENTRY_PAGE",
    ),
    "SYS_GRAPH_ID_NAMESPACE": ("GRAPH_ID", "NAMESPACE_ID", "NAME", "VERTEX_TYPE_ID"),
    "SYS_GRAPH_VERTEX_TYPE": (
        "GRAPH_ID", "VERTEX_TYPE_ID", "NAME", "NAMESPACE_ID", "LABEL_ID",
        "CURRENT_SCHEMA_LAYOUT_ID", "PROPERTY_TABLE_ID", "STATUS",
    ),
    "SYS_GRAPH_PARTITION_KEY": ("GRAPH_ID", "VERTEX_TYPE_ID", "KEY_ORDINAL", "PROPERTY_ID"),
    "SYS_GRAPH_EDGE_TYPE": (
        "GRAPH_ID", "EDGE_TYPE_ID", "NAME", "SRC_VERTEX_TYPE_ID", "DST_VERTEX_TYPE_ID",
        "SLOT_PROFILE", "CURRENT_SCHEMA_LAYOUT_ID", "PROPERTY_TABLE_ID",
        "OUT_SORT_ORDINAL", "IN_SORT_ORDINAL", "OUT_SORT_DESC", "IN_SORT_DESC",
        "PROMOTE_AT_DEGREE", "SHARD_POLICY", "MIN_SHARDS", "MAX_SHARDS",
        "TARGET_EDGES_PER_SHARD", "STATUS",
    ),
    "SYS_GRAPH_LABEL": (
        "GRAPH_ID", "LABEL_ID", "NAME", "VERTEX_TYPE_ID", "LABEL_ROLE",
        "COMMON_ORDINAL", "STATUS",
    ),
    "SYS_GRAPH_PROPERTY": (
        "GRAPH_ID", "PROPERTY_ID", "OWNER_KIND", "OWNER_TYPE_ID", "NAME",
        "SQL_TYPE", "NULLABLE", "ORDINAL", "MAX_BYTES",
    ),
    "SYS_GRAPH_SCHEMA_LAYOUT": (
        "GRAPH_ID", "SCHEMA_LAYOUT_ID", "OWNER_KIND", "OWNER_TYPE_ID",
        "EDGE_INLINE_BYTES", "OUT_INLINE_BYTES", "IN_INLINE_BYTES", "SLOT_SIZE",
        "HASH_ALGO_VERSION", "OUT_SORT_ORDINAL", "IN_SORT_ORDINAL",
        "OUT_SORT_DESC", "IN_SORT_DESC", "STATUS",
    ),
    "SYS_GRAPH_INLINE_PROJ": (
        "GRAPH_ID", "SCHEMA_LAYOUT_ID", "DIRECTION", "ORDINAL", "PROPERTY_ID",
        "EXPRESSION_TEXT", "TARGET_TYPE", "ENCODED_WIDTH", "BASE_KIND", "BASE_INT",
        "BASE_TIME_TEXT", "UNIT", "OVERFLOW",
    ),
    "SYS_GRAPH_LABEL_SET": (
        "GRAPH_ID", "LABEL_SET_ID", "MEMBER_COUNT", "MEMBER_FINGERPRINT",
    ),
    "SYS_GRAPH_LABEL_SET_MEMBER": ("GRAPH_ID", "LABEL_SET_ID", "LABEL_ID"),
    "SYS_GRAPH_INDEX": (
        "GRAPH_ID", "INDEX_KIND", "TABLESPACE_ID", "ENTRY_FILE", "ENTRY_PAGE",
    ),
}


def fail(message):
    print(message)
    sys.exit(1)


def table_body(sql, name):
    match = re.search(
        r"CREATE TABLE\s+%s\b(.*?)\n/" % name, sql, re.S | re.I)
    if not match:
        fail("missing CREATE TABLE %s" % name)
    return match.group(1)


def main():
    header = (ROOT / "pkg/src/kernel/knl_database.h").read_text()
    initdb = (ROOT / "pkg/admin/scripts/initdb.sql").read_text()
    upgrade_dir = ROOT / "pkg/admin/scripts/rollUpgrade"
    engines = re.search(r"SYS_ENGINES_ID\s*=\s*1047", header)
    if not engines:
        fail("SYS_ENGINES_ID = 1047 not found")
    tail = header[engines.end():]
    count = re.search(r"SYS_TABLE_COUNT", tail)
    if not count:
        fail("SYS_TABLE_COUNT missing after SYS_ENGINES_ID")
    between = tail[:count.start()]

    for name, table_id, primary, unique in TABLES:
        enum = ENUM[name]
        found = re.search(r"%s\s*=\s*(\d+)" % enum, between)
        if not found:
            fail("%s = %d missing between SYS_ENGINES_ID and SYS_TABLE_COUNT" % (enum, table_id))
        if int(found.group(1)) != table_id:
            fail("%s is %s, expected %d" % (enum, found.group(1), table_id))

        body = table_body(initdb, name)
        system = re.search(r"SYSTEM\s+(\d+)\s+TABLESPACE\s+SYSAUX", body, re.I)
        if not system or int(system.group(1)) != table_id:
            fail("%s SYSTEM id is not %d TABLESPACE SYSAUX" % (name, table_id))
        if "PRIMARY KEY" not in body.upper():
            fail("%s has no PRIMARY KEY" % name)
        pk = re.search(r"PRIMARY KEY\s*\(([^)]*)\)", body, re.I)
        pk_cols = tuple(part.strip().strip('"').upper() for part in pk.group(1).split(","))
        if pk_cols != primary:
            fail("%s primary key %s != %s" % (name, pk_cols, primary))
        if unique:
            uniq = re.search(r"UNIQUE\s*\(([^)]*)\)", body, re.I)
            if not uniq:
                fail("%s missing UNIQUE (%s)" % (name, ", ".join(unique)))
            uniq_cols = tuple(part.strip().strip('"').upper() for part in uniq.group(1).split(","))
            if uniq_cols != unique:
                fail("%s unique %s != %s" % (name, uniq_cols, unique))
        for column in REQUIRED_COLUMNS[name]:
            if not re.search(r"\b%s\b" % column, body, re.I):
                fail("%s missing column %s" % (name, column))
        load = "ALTER SYSTEM LOAD DICTIONARY FOR %s" % name
        if load not in initdb.upper():
            fail("initdb missing %s" % load)

        upgrade = (upgrade_dir / ("%s_upgrade_1.sql" % name)).read_text()
        degrade = (upgrade_dir / ("%s_degrade_1.sql" % name)).read_text()
        if "CREATE TABLE %s" % name not in upgrade.upper():
            fail("upgrade script missing CREATE TABLE %s" % name)
        if "SYSTEM %d" % table_id not in upgrade.upper():
            fail("upgrade script missing SYSTEM %d" % table_id)
        if "ALTER SYSTEM LOAD DICTIONARY FOR %s" % name not in upgrade.upper():
            fail("upgrade script missing LOAD DICTIONARY for %s" % name)
        if "DROP TABLE %s" % name not in degrade.upper():
            fail("degrade script missing DROP TABLE %s" % name)

    print("graph catalog checks passed")


if __name__ == "__main__":
    main()
