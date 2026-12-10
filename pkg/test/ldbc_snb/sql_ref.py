#!/usr/bin/env python3
"""Run the official LDBC SNB Interactive PostgreSQL queries on the factorized test CSVs.

The checked-in postgres/ddl/load.sql expects already-merged CSV files. The cypher
test data ships one file per edge, so this loader joins those files into the official
tables and then executes the official read SQL unchanged. Epoch milliseconds in the
CSVs and substitution files are UTC instants.
"""
import csv
import datetime
import io
import json
import os
import sys

import psycopg2

ROOT = os.environ.get("LDBC_SNB_DATA", "/tmp/ldbc/repo/cypher/test-data")
SQL_DIR = os.environ.get("LDBC_SQL_DIR", "/tmp/ldbc/repo/postgres/queries")
SCHEMA = os.environ.get("LDBC_SCHEMA", "/tmp/ldbc/repo/postgres/ddl/schema.sql")
OUT = os.environ.get("LDBC_SQL_OUT", "/tmp/ldbc-sql-ref")

DATE_PARAMS = {"maxDate", "startDate", "minDate"}
INT_PARAMS = {
    "personId", "person1Id", "person2Id", "messageId", "durationDays", "month",
    "workFromYear",
}
STRING_PARAMS = {
    "firstName", "countryXName", "countryYName", "tagName", "countryName", "tagClassName",
}


def connect():
    conn = psycopg2.connect(dbname="ldbcsnb", user="ubuntu")
    conn.autocommit = False
    cur = conn.cursor()
    cur.execute("SET TIME ZONE 'UTC'")
    cur.execute("SET statement_timeout = '180s'")
    return conn


def read_csv(path):
    with open(path, newline="") as handle:
        return list(csv.reader(handle, delimiter="|"))


def copy_text(cur, table, columns, rows):
    buf = io.StringIO()
    for row in rows:
        buf.write("\t".join(row))
        buf.write("\n")
    buf.seek(0)
    colsql = ", ".join(columns)
    cur.copy_expert(f"COPY {table} ({colsql}) FROM STDIN", buf)


def ms_ts(value):
    return str(int(value))


def null_text(value):
    return "\\N" if value is None or value == "" else value.replace("\\", "\\\\").replace("\t", " ").replace("\n", " ")


def exec_script(cur, path):
    with open(path) as handle:
        text = handle.read()
    cur.execute(text)


def load_static(cur, root):
    static = os.path.join(root, "vanilla", "static")
    places = read_csv(os.path.join(static, "place_0_0.csv"))[1:]
    parts = read_csv(os.path.join(static, "place_isPartOf_place_0_0.csv"))[1:]
    parent = {child: container for child, container in parts}
    copy_text(cur, "place",
              ["pl_placeid", "pl_name", "pl_url", "pl_type", "pl_containerplaceid"],
              [[pid, name, url, typ, parent.get(pid, "\\N")] for pid, name, url, typ in places])
    orgs = read_csv(os.path.join(static, "organisation_0_0.csv"))[1:]
    org_place = {org: place for org, place in read_csv(os.path.join(static, "organisation_isLocatedIn_place_0_0.csv"))[1:]}
    copy_text(cur, "organisation",
              ["o_organisationid", "o_type", "o_name", "o_url", "o_placeid"],
              [[oid, typ, name, url, org_place[oid]] for oid, typ, name, url in orgs])
    classes = read_csv(os.path.join(static, "tagclass_0_0.csv"))[1:]
    subclass = {child: parent_id for child, parent_id in read_csv(os.path.join(static, "tagclass_isSubclassOf_tagclass_0_0.csv"))[1:]}
    copy_text(cur, "tagclass",
              ["tc_tagclassid", "tc_name", "tc_url", "tc_subclassoftagclassid"],
              [[cid, name, url, subclass.get(cid, "\\N")] for cid, name, url in classes])
    tags = read_csv(os.path.join(static, "tag_0_0.csv"))[1:]
    tag_class = {tag: cls for tag, cls in read_csv(os.path.join(static, "tag_hasType_tagclass_0_0.csv"))[1:]}
    copy_text(cur, "tag",
              ["t_tagid", "t_name", "t_url", "t_tagclassid"],
              [[tid, name, url, tag_class[tid]] for tid, name, url in tags])


def load_dynamic(cur, root):
    dynamic = os.path.join(root, "vanilla", "dynamic")
    people = read_csv(os.path.join(dynamic, "person_0_0.csv"))[1:]
    cities = {person: place for person, place in read_csv(os.path.join(dynamic, "person_isLocatedIn_place_0_0.csv"))[1:]}
    copy_text(cur, "person",
              ["p_personid", "p_firstname", "p_lastname", "p_gender", "p_birthday", "p_creationdate",
               "p_locationip", "p_browserused", "p_placeid"],
              [[pid, first, last, gender, ms_ts(birthday), ms_ts(created), ip, browser, cities[pid]]
               for pid, first, last, gender, birthday, created, ip, browser, _lang, _email in people])
    emails = []
    languages = []
    for pid, _first, _last, _gender, _birthday, _created, _ip, _browser, lang, email in people:
        for one in lang.split(";"):
            if one:
                languages.append([pid, one])
        for one in email.split(";"):
            if one:
                emails.append([pid, one])
    copy_text(cur, "person_email", ["pe_personid", "pe_email"], emails)
    copy_text(cur, "person_language", ["plang_personid", "plang_language"], languages)
    copy_text(cur, "person_tag", ["pt_personid", "pt_tagid"],
              read_csv(os.path.join(dynamic, "person_hasInterest_tag_0_0.csv"))[1:])
    copy_text(cur, "person_university", ["pu_personid", "pu_organisationid", "pu_classyear"],
              read_csv(os.path.join(dynamic, "person_studyAt_organisation_0_0.csv"))[1:])
    copy_text(cur, "person_company", ["pc_personid", "pc_organisationid", "pc_workfrom"],
              read_csv(os.path.join(dynamic, "person_workAt_organisation_0_0.csv"))[1:])
    knows = read_csv(os.path.join(dynamic, "person_knows_person_0_0.csv"))[1:]
    both = []
    seen = set()
    for left, right, created in knows:
        for a, b in ((left, right), (right, left)):
            key = (a, b)
            if key in seen:
                continue
            seen.add(key)
            both.append([a, b, ms_ts(created)])
    copy_text(cur, "knows", ["k_person1id", "k_person2id", "k_creationdate"], both)
    forums = read_csv(os.path.join(dynamic, "forum_0_0.csv"))[1:]
    mods = {forum: person for forum, person in read_csv(os.path.join(dynamic, "forum_hasModerator_person_0_0.csv"))[1:]}
    copy_text(cur, "forum", ["f_forumid", "f_title", "f_creationdate", "f_moderatorid"],
              [[fid, title, ms_ts(created), mods[fid]] for fid, title, created in forums])
    copy_text(cur, "forum_tag", ["ft_forumid", "ft_tagid"],
              read_csv(os.path.join(dynamic, "forum_hasTag_tag_0_0.csv"))[1:])
    members = read_csv(os.path.join(dynamic, "forum_hasMember_person_0_0.csv"))[1:]
    copy_text(cur, "forum_person", ["fp_forumid", "fp_personid", "fp_joindate"],
              [[fid, pid, ms_ts(joined)] for fid, pid, joined in members])
    creators = {}
    for mid, pid in read_csv(os.path.join(dynamic, "post_hasCreator_person_0_0.csv"))[1:]:
        creators[mid] = pid
    for mid, pid in read_csv(os.path.join(dynamic, "comment_hasCreator_person_0_0.csv"))[1:]:
        creators[mid] = pid
    located = {}
    for mid, pid in read_csv(os.path.join(dynamic, "post_isLocatedIn_place_0_0.csv"))[1:]:
        located[mid] = pid
    for mid, pid in read_csv(os.path.join(dynamic, "comment_isLocatedIn_place_0_0.csv"))[1:]:
        located[mid] = pid
    forum_of = {post: forum for forum, post in read_csv(os.path.join(dynamic, "forum_containerOf_post_0_0.csv"))[1:]}
    posts = []
    for mid, image, created, ip, browser, language, content, length in read_csv(os.path.join(dynamic, "post_0_0.csv"))[1:]:
        posts.append([
            mid, null_text(image), ms_ts(created), ip, browser, null_text(language), null_text(content), length,
            creators[mid], forum_of[mid], located[mid],
        ])
    copy_text(cur, "post",
              ["m_messageid", "m_ps_imagefile", "m_creationdate", "m_locationip", "m_browserused",
               "m_ps_language", "m_content", "m_length", "m_creatorid", "m_ps_forumid", "m_locationid"],
              posts)
    reply_post = {child: parent for child, parent in read_csv(os.path.join(dynamic, "comment_replyOf_post_0_0.csv"))[1:]}
    reply_comment = {child: parent for child, parent in read_csv(os.path.join(dynamic, "comment_replyOf_comment_0_0.csv"))[1:]}
    comments = []
    for mid, created, ip, browser, content, length in read_csv(os.path.join(dynamic, "comment_0_0.csv"))[1:]:
        comments.append([
            mid, ms_ts(created), ip, browser, null_text(content), length, creators[mid], located[mid],
            reply_post.get(mid, "\\N"), reply_comment.get(mid, "\\N"),
        ])
    copy_text(cur, "comment",
              ["m_messageid", "m_creationdate", "m_locationip", "m_browserused", "m_content", "m_length",
               "m_creatorid", "m_locationid", "m_replyof_post", "m_replyof_comment"],
              comments)
    tags = read_csv(os.path.join(dynamic, "post_hasTag_tag_0_0.csv"))[1:]
    tags += read_csv(os.path.join(dynamic, "comment_hasTag_tag_0_0.csv"))[1:]
    copy_text(cur, "message_tag", ["mt_messageid", "mt_tagid"], tags)
    likes = []
    for person, message, created in read_csv(os.path.join(dynamic, "person_likes_post_0_0.csv"))[1:]:
        likes.append([person, message, ms_ts(created)])
    for person, message, created in read_csv(os.path.join(dynamic, "person_likes_comment_0_0.csv"))[1:]:
        likes.append([person, message, ms_ts(created)])
    copy_text(cur, "likes", ["l_personid", "l_messageid", "l_creationdate"], likes)


MESSAGE_SQL = """
CREATE TABLE message AS
    SELECT m_messageid, m_ps_imagefile, m_creationdate, m_locationip, m_browserused, m_ps_language,
           m_content, m_length, m_creatorid, m_locationid, m_ps_forumid, NULL::bigint AS m_c_replyof
    FROM post
    UNION ALL
    SELECT m_messageid, NULL::varchar, m_creationdate, m_locationip, m_browserused, NULL::varchar,
           m_content, m_length, m_creatorid, m_locationid, NULL::bigint,
           coalesce(m_replyof_post, m_replyof_comment)
    FROM comment;
DROP TABLE post;
DROP TABLE comment;
CREATE TABLE country AS
    SELECT city.pl_placeid AS ctry_city, ctry.pl_name AS ctry_name
    FROM place city, place ctry
    WHERE city.pl_containerplaceid = ctry.pl_placeid
      AND ctry.pl_type = 'country';
"""

INDEX_SQL = """
CREATE INDEX ON knows (k_person1id);
CREATE INDEX ON knows (k_person2id);
CREATE INDEX ON message (m_creatorid);
CREATE INDEX ON message (m_c_replyof);
CREATE INDEX ON message (m_creationdate);
CREATE INDEX ON message_tag (mt_messageid);
CREATE INDEX ON likes (l_messageid);
CREATE INDEX ON likes (l_personid);
CREATE INDEX ON forum_person (fp_personid);
CREATE INDEX ON person (p_personid);
"""


def prepare(conn):
    cur = conn.cursor()
    exec_script(cur, SCHEMA)
    # schema.sql declares timestamps. Staging integers are cast at insert time by
    # altering the timestamp columns to bigint for the COPY, then converting.
    for table, column, kind in (
        ("person", "p_birthday", "date"),
        ("person", "p_creationdate", "timestamptz"),
        ("knows", "k_creationdate", "timestamptz"),
        ("likes", "l_creationdate", "timestamptz"),
        ("forum", "f_creationdate", "timestamptz"),
        ("forum_person", "fp_joindate", "timestamptz"),
        ("post", "m_creationdate", "timestamptz"),
        ("comment", "m_creationdate", "timestamptz"),
    ):
        cur.execute(f"ALTER TABLE {table} ALTER COLUMN {column} TYPE bigint USING NULL")
    load_static(cur, ROOT)
    load_dynamic(cur, ROOT)
    for table, column, kind in (
        ("person", "p_creationdate", "timestamptz"),
        ("knows", "k_creationdate", "timestamptz"),
        ("likes", "l_creationdate", "timestamptz"),
        ("forum", "f_creationdate", "timestamptz"),
        ("forum_person", "fp_joindate", "timestamptz"),
        ("post", "m_creationdate", "timestamptz"),
        ("comment", "m_creationdate", "timestamptz"),
    ):
        cur.execute(
            f"ALTER TABLE {table} ALTER COLUMN {column} TYPE timestamptz "
            f"USING (timestamptz 'epoch' + {column} * interval '1 millisecond')"
        )
    cur.execute(
        "ALTER TABLE person ALTER COLUMN p_birthday TYPE date "
        "USING ((timestamptz 'epoch' + p_birthday * interval '1 millisecond') AT TIME ZONE 'UTC')::date"
    )
    cur.execute(MESSAGE_SQL)
    cur.execute(INDEX_SQL)
    conn.commit()
    cur.execute("SELECT count(*) FROM person")
    people = cur.fetchone()[0]
    cur.execute("SELECT count(*) FROM message")
    messages = cur.fetchone()[0]
    print(f"loaded people={people} messages={messages}", flush=True)


def strip_sql(text):
    out = []
    i = 0
    while i < len(text):
        if text.startswith("/*", i):
            end = text.find("*/", i + 2)
            i = len(text) if end < 0 else end + 2
            continue
        if text.startswith("--", i):
            end = text.find("\n", i)
            i = len(text) if end < 0 else end
            continue
        out.append(text[i])
        i += 1
    return "".join(out).strip().rstrip(";").strip()


def literal(name, value):
    if name in INT_PARAMS:
        return str(int(value))
    if name in DATE_PARAMS:
        ms = int(value)
        stamp = datetime.datetime.fromtimestamp(ms / 1000, datetime.timezone.utc)
        return "timestamptz '" + stamp.strftime("%Y-%m-%d %H:%M:%S.%f") + "+00'"
    if name in STRING_PARAMS:
        return "'" + value.replace("'", "''") + "'"
    raise KeyError(name)


def bind(sql, params):
    names = sorted(params, key=len, reverse=True)
    pieces = []
    i = 0
    while i < len(sql):
        if sql[i] == ":":
            matched = None
            for name in names:
                if sql.startswith(name, i + 1) and (i + 1 + len(name) == len(sql) or not sql[i + 1 + len(name)].isalnum()):
                    matched = name
                    break
            if matched is not None:
                pieces.append(literal(matched, params[matched]))
                i += 1 + len(matched)
                continue
        pieces.append(sql[i])
        i += 1
    return "".join(pieces)


def to_millis(value):
    if value.tzinfo is None:
        value = value.replace(tzinfo=datetime.timezone.utc)
    epoch = datetime.datetime(1970, 1, 1, tzinfo=datetime.timezone.utc)
    return int(round((value - epoch).total_seconds() * 1000))


def canon(value):
    if value is None:
        return None
    if isinstance(value, bool):
        return value
    if isinstance(value, int):
        return value
    if isinstance(value, float):
        return value
    if isinstance(value, datetime.datetime):
        return to_millis(value)
    if isinstance(value, datetime.date):
        return value.isoformat()
    if isinstance(value, str):
        return value
    if isinstance(value, list):
        return [canon(item) for item in value]
    text = str(value)
    if text.isdigit() or (text.startswith("-") and text[1:].isdigit()):
        return int(text)
    return text


def sort_triples(rows):
    return sorted(rows, key=lambda item: (item[0], int(item[1]), item[2]))


def post_ic1(row):
    row[8] = sorted(row[8] or [])
    row[9] = sorted(row[9] or [])
    unis = row[11] or []
    companies = row[12] or []
    row[11] = sort_triples([[item[0], int(item[1]), item[2]] for item in unis])
    row[12] = sort_triples([[item[0], int(item[1]), item[2]] for item in companies])
    return row


def post_ic12(row):
    row[3] = sorted(row[3] or [])
    return row


def person_path(person1, edges):
    if not edges:
        return [int(person1)]
    ids = [int(edges[0][0])]
    for edge in edges:
        ids.append(int(edge[1]))
    return ids


def post_ic14(person1, row):
    path, score = row
    half = int(round(float(score) * 2))
    return [person_path(person1, path or []), f"{half / 2:.1f}"]


def load_params(number):
    path = os.path.join(ROOT, "substitution_parameters", f"interactive_{number}_param.txt")
    with open(path, newline="") as handle:
        rows = list(csv.reader(handle, delimiter="|"))
    header = rows[0]
    return header, [dict(zip(header, row)) for row in rows[1:]]


QUERIES = [
    ("interactive-complex-1", "interactive-complex-1.sql", 1, post_ic1),
    ("interactive-complex-2", "interactive-complex-2.sql", 2, None),
    ("interactive-complex-3", "interactive-complex-3.sql", 3, None),
    ("interactive-complex-4", "interactive-complex-4.sql", 4, None),
    ("interactive-complex-5", "interactive-complex-5.sql", 5, None),
    ("interactive-complex-6", "interactive-complex-6.sql", 6, None),
    ("interactive-complex-7", "interactive-complex-7.sql", 7, None),
    ("interactive-complex-8", "interactive-complex-8.sql", 8, None),
    ("interactive-complex-9", "interactive-complex-9.sql", 9, None),
    ("interactive-complex-10", "interactive-complex-10.sql", 10, None),
    ("interactive-complex-11", "interactive-complex-11.sql", 11, None),
    ("interactive-complex-12", "interactive-complex-12.sql", 12, post_ic12),
    ("interactive-complex-13", "interactive-complex-13.sql", 13, None),
    ("interactive-complex-14", "interactive-complex-14.sql", 14, "ic14"),
]


IS6_SPEC = """
WITH RECURSIVE chain(id, parent) AS (
    SELECT m_messageid, m_c_replyof FROM message WHERE m_messageid = :messageId
    UNION ALL
    SELECT m.m_messageid, m.m_c_replyof FROM message m, chain c WHERE m.m_messageid = c.parent
)
SELECT f_forumid, f_title, p_personid, p_firstname, p_lastname
FROM chain, message, forum, person
WHERE chain.parent IS NULL
  AND message.m_messageid = chain.id
  AND message.m_ps_forumid = f_forumid
  AND f_moderatorid = p_personid
"""


def run_one(cur, sql, params, reshape):
    bound = bind(sql, params)
    cur.execute(bound)
    rows = []
    for raw in cur.fetchall():
        row = [canon(cell) for cell in raw]
        if reshape == "ic14":
            row = post_ic14(params["person1Id"], row)
        elif reshape is not None:
            row = reshape(row)
        rows.append(row)
    if reshape == "ic14":
        rows.sort(key=lambda item: (-float(item[1]), item[0]))
    return rows


def short_params(cur):
    cur.execute("SELECT p_personid FROM person ORDER BY p_personid")
    people = [str(row[0]) for row in cur.fetchall()]
    cur.execute("SELECT m_messageid FROM message ORDER BY m_messageid")
    messages = [str(row[0]) for row in cur.fetchall()]
    return people, messages


def write_query(snapshot, name, columns, cases):
    dest = os.path.join(OUT, snapshot)
    os.makedirs(dest, exist_ok=True)
    payload = {"query": name, "snapshot": snapshot, "columns": columns, "cases": cases}
    with open(os.path.join(dest, name + ".json"), "w") as handle:
        json.dump(payload, handle, ensure_ascii=False, indent=2)
        handle.write("\n")


def run_reads(conn, snapshot):
    cur = conn.cursor()
    texts = {}
    for name, filename, _number, _reshape in QUERIES:
        with open(os.path.join(SQL_DIR, filename)) as handle:
            texts[name] = strip_sql(handle.read())
    for name, _filename, number, reshape in QUERIES:
        _header, params = load_params(number)
        cases = []
        for param in params:
            rows = run_one(cur, texts[name], param, reshape)
            cases.append({"params": param, "rows": rows})
            print(f"{snapshot} {name} {param} rows={len(rows)}", flush=True)
        columns = [desc[0] for desc in cur.description] if cases else []
        if name == "interactive-complex-14":
            columns = ["personIdsInPath", "pathWeight"]
        write_query(snapshot, name, columns, cases)
    people, messages = short_params(cur)
    shorts = {
        "interactive-short-1": ("interactive-short-1.sql", [{"personId": pid} for pid in people]),
        "interactive-short-2": ("interactive-short-2.sql", [{"personId": pid} for pid in people]),
        "interactive-short-3": ("interactive-short-3.sql", [{"personId": pid} for pid in people]),
        "interactive-short-4": ("interactive-short-4.sql", [{"messageId": mid} for mid in messages]),
        "interactive-short-5": ("interactive-short-5.sql", [{"messageId": mid} for mid in messages]),
        "interactive-short-7": ("interactive-short-7.sql", [{"messageId": mid} for mid in messages]),
    }
    for name, (filename, params) in shorts.items():
        with open(os.path.join(SQL_DIR, filename)) as handle:
            sql = strip_sql(handle.read())
        cases = []
        for param in params:
            rows = run_one(cur, sql, param, None)
            cases.append({"params": param, "rows": rows})
        columns = [desc[0] for desc in cur.description]
        write_query(snapshot, name, columns, cases)
        print(f"{snapshot} {name} cases={len(cases)}", flush=True)
    # IS6: keep the official statement and the spec walk side by side.
    with open(os.path.join(SQL_DIR, "interactive-short-6.sql")) as handle:
        official = strip_sql(handle.read())
    differ = 0
    cases = []
    official_cases = []
    for mid in messages:
        param = {"messageId": mid}
        spec_rows = run_one(cur, IS6_SPEC, param, None)
        official_rows = run_one(cur, official, param, None)
        if spec_rows != official_rows:
            differ += 1
        cases.append({"params": param, "rows": spec_rows})
        official_cases.append({"params": param, "rows": official_rows})
    write_query(snapshot, "interactive-short-6",
                ["forumId", "forumTitle", "moderatorId", "moderatorFirstName", "moderatorLastName"], cases)
    print(f"{snapshot} interactive-short-6 cases={len(cases)} official_sql_differs={differ}", flush=True)
    with open(os.path.join(OUT, snapshot, "interactive-short-6-official.json"), "w") as handle:
        json.dump({"differs": differ, "cases": official_cases}, handle)
        handle.write("\n")
    conn.commit()


def split_semi(text):
    if text is None or text == "":
        return []
    return [part for part in text.split(";") if part != ""]


def apply_updates(conn):
    cur = conn.cursor()
    events = []
    seq = 0
    for name in ("updateStream_0_0_person.csv", "updateStream_0_0_forum.csv"):
        with open(os.path.join(ROOT, "update_streams", name), newline="") as handle:
            for line in handle:
                parts = line.rstrip("\n").split("|")
                events.append((int(parts[0]), seq, int(parts[2]), parts[3:]))
                seq += 1
    events.sort()
    for _when, _seq, op, fields in events:
        if op == 1:
            cur.execute(
                "INSERT INTO person VALUES (%s,%s,%s,%s,"
                "((timestamptz 'epoch' + %s * interval '1 millisecond') AT TIME ZONE 'UTC')::date,"
                "timestamptz 'epoch' + %s * interval '1 millisecond',%s,%s,%s)",
                (int(fields[0]), fields[1], fields[2], fields[3], int(fields[4]), int(fields[5]),
                 fields[6], fields[7], int(fields[8])))
            for email in split_semi(fields[10]):
                cur.execute("INSERT INTO person_email VALUES (%s,%s)", (int(fields[0]), email))
            for lang in split_semi(fields[9]):
                cur.execute("INSERT INTO person_language VALUES (%s,%s)", (int(fields[0]), lang))
            for tag in split_semi(fields[11]):
                cur.execute("INSERT INTO person_tag VALUES (%s,%s)", (int(fields[0]), int(tag)))
            for pair in split_semi(fields[12]):
                org, year = pair.split(",")
                cur.execute("INSERT INTO person_university VALUES (%s,%s,%s)",
                            (int(fields[0]), int(org), int(year)))
            for pair in split_semi(fields[13]):
                org, year = pair.split(",")
                cur.execute("INSERT INTO person_company VALUES (%s,%s,%s)",
                            (int(fields[0]), int(org), int(year)))
        elif op in (2, 3):
            cur.execute(
                "INSERT INTO likes VALUES (%s,%s, timestamptz 'epoch' + %s * interval '1 millisecond')",
                (int(fields[0]), int(fields[1]), int(fields[2])))
        elif op == 4:
            cur.execute(
                "INSERT INTO forum VALUES (%s,%s, timestamptz 'epoch' + %s * interval '1 millisecond', %s)",
                (int(fields[0]), fields[1], int(fields[2]), int(fields[3])))
            for tag in split_semi(fields[4]):
                cur.execute("INSERT INTO forum_tag VALUES (%s,%s)", (int(fields[0]), int(tag)))
        elif op == 5:
            cur.execute(
                "INSERT INTO forum_person VALUES (%s,%s, timestamptz 'epoch' + %s * interval '1 millisecond')",
                (int(fields[0]), int(fields[1]), int(fields[2])))
        elif op == 6:
            cur.execute(
                "INSERT INTO message (m_messageid, m_ps_imagefile, m_creationdate, m_locationip, m_browserused,"
                " m_ps_language, m_content, m_length, m_creatorid, m_locationid, m_ps_forumid, m_c_replyof) "
                "VALUES (%s,%s, timestamptz 'epoch' + %s * interval '1 millisecond', %s,%s,%s,%s,%s,%s,%s,%s,NULL)",
                (int(fields[0]), fields[1] or None, int(fields[2]), fields[3], fields[4], fields[5] or None,
                 fields[6] or None, int(fields[7]), int(fields[8]), int(fields[10]), int(fields[9])))
            for tag in split_semi(fields[11]):
                cur.execute("INSERT INTO message_tag VALUES (%s,%s)", (int(fields[0]), int(tag)))
        elif op == 7:
            parent = int(fields[8]) + int(fields[9]) + 1
            cur.execute(
                "INSERT INTO message (m_messageid, m_creationdate, m_locationip, m_browserused, m_content,"
                " m_length, m_creatorid, m_locationid, m_c_replyof) "
                "VALUES (%s, timestamptz 'epoch' + %s * interval '1 millisecond', %s,%s,%s,%s,%s,%s,%s)",
                (int(fields[0]), int(fields[1]), fields[2], fields[3], fields[4] or None, int(fields[5]),
                 int(fields[6]), int(fields[7]), parent))
            for tag in split_semi(fields[10]):
                cur.execute("INSERT INTO message_tag VALUES (%s,%s)", (int(fields[0]), int(tag)))
        elif op == 8:
            created = int(fields[2])
            cur.execute(
                "INSERT INTO knows VALUES (%s,%s, timestamptz 'epoch' + %s * interval '1 millisecond'),"
                "(%s,%s, timestamptz 'epoch' + %s * interval '1 millisecond')",
                (int(fields[0]), int(fields[1]), created, int(fields[1]), int(fields[0]), created))
        else:
            raise SystemExit(f"unknown update {op}")
    conn.commit()
    cur.execute("SELECT count(*) FROM person")
    people = cur.fetchone()[0]
    cur.execute("SELECT count(*) FROM message")
    messages = cur.fetchone()[0]
    print(f"updated people={people} messages={messages} events={len(events)}", flush=True)


def main():
    conn = connect()
    prepare(conn)
    run_reads(conn, "initial")
    apply_updates(conn)
    run_reads(conn, "updated")
    conn.close()
    print("sql reference written", OUT)


if __name__ == "__main__":
    sys.exit(main())
