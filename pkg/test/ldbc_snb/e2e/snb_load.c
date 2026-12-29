#define _GNU_SOURCE
#include "snb_conn.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAX_FIELD 16
#define MAX_LINE 4096

static snb_conn_t *g_conn;
static uint32_t g_since_commit;

static int fail(const char *what)
{
    fprintf(stderr, "%s: %s\n", what, snb_conn_error(g_conn));
    return -1;
}

static int exec_sql(const char *sql)
{
    if (snb_conn_exec(g_conn, sql) != 0) {
        fprintf(stderr, "SQL failed: %s\n%s\n", sql, snb_conn_error(g_conn));
        return -1;
    }
    g_since_commit++;
    if (g_since_commit >= 200) {
        if (snb_conn_exec(g_conn, "COMMIT") != 0) {
            return fail("COMMIT");
        }
        g_since_commit = 0;
    }
    return 0;
}

static int bind_value(const char *name, const char *value)
{
    char sql[2048];
    char quoted[1600];
    size_t n = 0;
    const char *p;

    if (strchr(value, '"') != NULL) {
        fprintf(stderr, "bind value contains double quote: %s\n", name);
        return -1;
    }
    for (p = value; *p != '\0'; p++) {
        if (n + 2 >= sizeof(quoted)) {
            fprintf(stderr, "bind value too long: %s\n", name);
            return -1;
        }
        if (*p == '\'') {
            quoted[n++] = '\'';
        }
        quoted[n++] = *p;
    }
    quoted[n] = '\0';
    snprintf(sql, sizeof(sql), "GRAPH BIND %s '%s'", name, quoted);
    return exec_sql(sql);
}

static void epoch_date(const char *ms, char *out, size_t cap)
{
    time_t sec = (time_t)(strtoll(ms, NULL, 10) / 1000);
    struct tm tm;
    gmtime_r(&sec, &tm);
    snprintf(out, cap, "%04d-%02d-%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
}

static int split_line(char *line, char **fields, int max_fields)
{
    int n = 0;
    char *p = line;
    while (n < max_fields) {
        fields[n++] = p;
        p = strchr(p, '|');
        if (p == NULL) {
            break;
        }
        *p = '\0';
        p++;
    }
    if (n > 0) {
        size_t len = strlen(fields[n - 1]);
        while (len > 0 && (fields[n - 1][len - 1] == '\n' || fields[n - 1][len - 1] == '\r')) {
            fields[n - 1][--len] = '\0';
        }
    }
    return n;
}

static FILE *open_csv(const char *root, const char *rel)
{
    char path[1024];
    FILE *fp;
    snprintf(path, sizeof(path), "%s/%s", root, rel);
    fp = fopen(path, "r");
    if (fp == NULL) {
        fprintf(stderr, "cannot open %s\n", path);
    }
    return fp;
}

static const char *place_label(const char *type)
{
    if (strcmp(type, "city") == 0) {
        return "City";
    }
    if (strcmp(type, "country") == 0) {
        return "Country";
    }
    return "Continent";
}

static const char *org_label(const char *type)
{
    return strcmp(type, "university") == 0 ? "University" : "Company";
}

static int load_places(const char *root)
{
    FILE *fp = open_csv(root, "vanilla/static/place_0_0.csv");
    char line[MAX_LINE];
    char *f[MAX_FIELD];
    char sql[512];
    if (fp == NULL) {
        return -1;
    }
    if (fgets(line, sizeof(line), fp) == NULL) {
        fclose(fp);
        return -1;
    }
    while (fgets(line, sizeof(line), fp) != NULL) {
        if (split_line(line, f, MAX_FIELD) < 4) {
            fclose(fp);
            return -1;
        }
        if (bind_value("id", f[0]) != 0 || bind_value("name", f[1]) != 0 || bind_value("url", f[2]) != 0) {
            fclose(fp);
            return -1;
        }
        snprintf(sql, sizeof(sql), "CREATE (n:Place:%s {id: $id, name: $name, url: $url})", place_label(f[3]));
        if (exec_sql(sql) != 0) {
            fclose(fp);
            return -1;
        }
    }
    fclose(fp);
    return 0;
}

static int load_orgs(const char *root)
{
    FILE *fp = open_csv(root, "vanilla/static/organisation_0_0.csv");
    char line[MAX_LINE];
    char *f[MAX_FIELD];
    char sql[512];
    if (fp == NULL) {
        return -1;
    }
    if (fgets(line, sizeof(line), fp) == NULL) {
        fclose(fp);
        return -1;
    }
    while (fgets(line, sizeof(line), fp) != NULL) {
        if (split_line(line, f, MAX_FIELD) < 4) {
            fclose(fp);
            return -1;
        }
        if (bind_value("id", f[0]) != 0 || bind_value("name", f[2]) != 0 || bind_value("url", f[3]) != 0) {
            fclose(fp);
            return -1;
        }
        snprintf(sql, sizeof(sql), "CREATE (n:Organisation:%s {id: $id, name: $name, url: $url})", org_label(f[1]));
        if (exec_sql(sql) != 0) {
            fclose(fp);
            return -1;
        }
    }
    fclose(fp);
    return 0;
}

static int load_named(const char *root, const char *rel, const char *type)
{
    FILE *fp = open_csv(root, rel);
    char line[MAX_LINE];
    char *f[MAX_FIELD];
    char sql[512];
    if (fp == NULL) {
        return -1;
    }
    if (fgets(line, sizeof(line), fp) == NULL) {
        fclose(fp);
        return -1;
    }
    while (fgets(line, sizeof(line), fp) != NULL) {
        if (split_line(line, f, MAX_FIELD) < 3) {
            fclose(fp);
            return -1;
        }
        if (bind_value("id", f[0]) != 0 || bind_value("name", f[1]) != 0 || bind_value("url", f[2]) != 0) {
            fclose(fp);
            return -1;
        }
        snprintf(sql, sizeof(sql), "CREATE (n:%s {id: $id, name: $name, url: $url})", type);
        if (exec_sql(sql) != 0) {
            fclose(fp);
            return -1;
        }
    }
    fclose(fp);
    return 0;
}

static int load_persons(const char *root)
{
    FILE *fp = open_csv(root, "vanilla/dynamic/person_0_0.csv");
    char line[MAX_LINE];
    char *f[MAX_FIELD];
    char birthday[16];
    if (fp == NULL) {
        return -1;
    }
    if (fgets(line, sizeof(line), fp) == NULL) {
        fclose(fp);
        return -1;
    }
    while (fgets(line, sizeof(line), fp) != NULL) {
        if (split_line(line, f, MAX_FIELD) < 10) {
            fclose(fp);
            return -1;
        }
        epoch_date(f[4], birthday, sizeof(birthday));
        if (bind_value("id", f[0]) != 0 || bind_value("firstName", f[1]) != 0 || bind_value("lastName", f[2]) != 0 ||
            bind_value("gender", f[3]) != 0 || bind_value("birthday", birthday) != 0 ||
            bind_value("creationDate", f[5]) != 0 || bind_value("locationIP", f[6]) != 0 ||
            bind_value("browserUsed", f[7]) != 0 || bind_value("speaks", f[8]) != 0 ||
            bind_value("languages", f[8]) != 0 || bind_value("email", f[9]) != 0) {
            fclose(fp);
            return -1;
        }
        if (exec_sql("CREATE (n:Person {id: $id, firstName: $firstName, lastName: $lastName, gender: $gender, "
                     "birthday: $birthday, creationDate: $creationDate, locationIP: $locationIP, "
                     "browserUsed: $browserUsed, speaks: $speaks, languages: $languages, email: $email})") != 0) {
            fclose(fp);
            return -1;
        }
    }
    fclose(fp);
    return 0;
}

static int load_forums(const char *root)
{
    FILE *fp = open_csv(root, "vanilla/dynamic/forum_0_0.csv");
    char line[MAX_LINE];
    char *f[MAX_FIELD];
    if (fp == NULL) {
        return -1;
    }
    if (fgets(line, sizeof(line), fp) == NULL) {
        fclose(fp);
        return -1;
    }
    while (fgets(line, sizeof(line), fp) != NULL) {
        if (split_line(line, f, MAX_FIELD) < 3) {
            fclose(fp);
            return -1;
        }
        if (bind_value("id", f[0]) != 0 || bind_value("title", f[1]) != 0 || bind_value("creationDate", f[2]) != 0) {
            fclose(fp);
            return -1;
        }
        if (exec_sql("CREATE (n:Forum {id: $id, title: $title, creationDate: $creationDate})") != 0) {
            fclose(fp);
            return -1;
        }
    }
    fclose(fp);
    return 0;
}

static int load_posts(const char *root)
{
    FILE *fp = open_csv(root, "vanilla/dynamic/post_0_0.csv");
    char line[MAX_LINE];
    char *f[MAX_FIELD];
    if (fp == NULL) {
        return -1;
    }
    if (fgets(line, sizeof(line), fp) == NULL) {
        fclose(fp);
        return -1;
    }
    while (fgets(line, sizeof(line), fp) != NULL) {
        int n = split_line(line, f, MAX_FIELD);
        if (n < 8) {
            fclose(fp);
            return -1;
        }
        if (bind_value("id", f[0]) != 0 || bind_value("creationDate", f[2]) != 0 || bind_value("locationIP", f[3]) != 0 ||
            bind_value("browserUsed", f[4]) != 0 || bind_value("length", f[7]) != 0) {
            fclose(fp);
            return -1;
        }
        if (f[1][0] != '\0' && bind_value("imageFile", f[1]) != 0) {
            fclose(fp);
            return -1;
        }
        if (f[5][0] != '\0' && bind_value("language", f[5]) != 0) {
            fclose(fp);
            return -1;
        }
        if (f[6][0] != '\0' && bind_value("content", f[6]) != 0) {
            fclose(fp);
            return -1;
        }
        if (f[1][0] != '\0' && f[6][0] != '\0' && f[5][0] != '\0') {
            if (exec_sql("CREATE (n:Post:Message {id: $id, imageFile: $imageFile, creationDate: $creationDate, "
                         "locationIP: $locationIP, browserUsed: $browserUsed, language: $language, content: $content, "
                         "length: $length})") != 0) {
                fclose(fp);
                return -1;
            }
        } else if (f[1][0] != '\0') {
            if (exec_sql("CREATE (n:Post:Message {id: $id, imageFile: $imageFile, creationDate: $creationDate, "
                         "locationIP: $locationIP, browserUsed: $browserUsed, length: $length})") != 0) {
                fclose(fp);
                return -1;
            }
        } else if (f[6][0] != '\0' && f[5][0] != '\0') {
            if (exec_sql("CREATE (n:Post:Message {id: $id, creationDate: $creationDate, locationIP: $locationIP, "
                         "browserUsed: $browserUsed, language: $language, content: $content, length: $length})") != 0) {
                fclose(fp);
                return -1;
            }
        } else {
            if (exec_sql("CREATE (n:Post:Message {id: $id, creationDate: $creationDate, locationIP: $locationIP, "
                         "browserUsed: $browserUsed, length: $length})") != 0) {
                fclose(fp);
                return -1;
            }
        }
    }
    fclose(fp);
    return 0;
}

static int load_comments(const char *root)
{
    FILE *fp = open_csv(root, "vanilla/dynamic/comment_0_0.csv");
    char line[MAX_LINE];
    char *f[MAX_FIELD];
    if (fp == NULL) {
        return -1;
    }
    if (fgets(line, sizeof(line), fp) == NULL) {
        fclose(fp);
        return -1;
    }
    while (fgets(line, sizeof(line), fp) != NULL) {
        if (split_line(line, f, MAX_FIELD) < 6) {
            fclose(fp);
            return -1;
        }
        if (bind_value("id", f[0]) != 0 || bind_value("creationDate", f[1]) != 0 || bind_value("locationIP", f[2]) != 0 ||
            bind_value("browserUsed", f[3]) != 0 || bind_value("content", f[4]) != 0 || bind_value("length", f[5]) != 0) {
            fclose(fp);
            return -1;
        }
        if (exec_sql("CREATE (n:Comment:Message {id: $id, creationDate: $creationDate, locationIP: $locationIP, "
                     "browserUsed: $browserUsed, content: $content, length: $length})") != 0) {
            fclose(fp);
            return -1;
        }
    }
    fclose(fp);
    return 0;
}

static int load_edges(const char *root, const char *rel, const char *stmt, int props)
{
    FILE *fp = open_csv(root, rel);
    char line[MAX_LINE];
    char *f[MAX_FIELD];
    if (fp == NULL) {
        return -1;
    }
    if (fgets(line, sizeof(line), fp) == NULL) {
        fclose(fp);
        return -1;
    }
    while (fgets(line, sizeof(line), fp) != NULL) {
        int n = split_line(line, f, MAX_FIELD);
        if (n < 2 + props) {
            fclose(fp);
            return -1;
        }
        if (bind_value("src", f[0]) != 0 || bind_value("dst", f[1]) != 0) {
            fclose(fp);
            return -1;
        }
        if (props > 0 && bind_value("prop", f[2]) != 0) {
            fclose(fp);
            return -1;
        }
        if (exec_sql(stmt) != 0) {
            fclose(fp);
            return -1;
        }
    }
    fclose(fp);
    return 0;
}

static int count_query(const char *sql, long expect, const char *name)
{
    snb_result_t result;
    long got;
    if (snb_conn_query(g_conn, sql, &result) != 0) {
        fprintf(stderr, "count %s failed: %s\n", name, snb_conn_error(g_conn));
        return -1;
    }
    if (result.row_count != 1 || result.col_count < 1) {
        fprintf(stderr, "count %s returned %u rows\n", name, result.row_count);
        snb_result_free(&result);
        return -1;
    }
    got = strtol(result.cells, NULL, 10);
    snb_result_free(&result);
    printf("count %s %ld expect %ld\n", name, got, expect);
    return got == expect ? 0 : -1;
}

static int check_counts(void)
{
    int rc = 0;
    rc |= count_query("MATCH (n:Place) RETURN count(*)", 1460, "Place");
    rc |= count_query("MATCH (n:Organisation) RETURN count(*)", 7955, "Organisation");
    rc |= count_query("MATCH (n:TagClass) RETURN count(*)", 71, "TagClass");
    rc |= count_query("MATCH (n:Tag) RETURN count(*)", 16080, "Tag");
    rc |= count_query("MATCH (n:Person) RETURN count(*)", 222, "Person");
    rc |= count_query("MATCH (n:Forum) RETURN count(*)", 805, "Forum");
    rc |= count_query("MATCH (n:Post) RETURN count(*)", 5924, "Post");
    rc |= count_query("MATCH (n:Comment) RETURN count(*)", 2218, "Comment");
    rc |= count_query("MATCH (:Place)-[:IS_PART_OF]->(:Place) RETURN count(*)", 1454, "IS_PART_OF");
    rc |= count_query("MATCH (:Organisation)-[:IS_LOCATED_IN]->(:Place) RETURN count(*)", 7955, "ORG_LOCATED");
    rc |= count_query("MATCH (:Tag)-[:HAS_TYPE]->(:TagClass) RETURN count(*)", 16080, "HAS_TYPE");
    rc |= count_query("MATCH (:TagClass)-[:IS_SUBCLASS_OF]->(:TagClass) RETURN count(*)", 70, "IS_SUBCLASS_OF");
    rc |= count_query("MATCH (:Person)-[:IS_LOCATED_IN]->(:Place) RETURN count(*)", 222, "PERSON_LOCATED");
    rc |= count_query("MATCH (:Person)-[:HAS_INTEREST]->(:Tag) RETURN count(*)", 4777, "HAS_INTEREST");
    rc |= count_query("MATCH (:Person)-[:KNOWS]->(:Person) RETURN count(*)", 825, "KNOWS");
    rc |= count_query("MATCH (:Person)-[:STUDY_AT]->(:Organisation) RETURN count(*)", 180, "STUDY_AT");
    rc |= count_query("MATCH (:Person)-[:WORK_AT]->(:Organisation) RETURN count(*)", 485, "WORK_AT");
    rc |= count_query("MATCH (:Person)-[:LIKES]->(:Post) RETURN count(*)", 759, "LIKES_POST");
    rc |= count_query("MATCH (:Person)-[:LIKES]->(:Comment) RETURN count(*)", 624, "LIKES_COMMENT");
    rc |= count_query("MATCH (:Forum)-[:HAS_MODERATOR]->(:Person) RETURN count(*)", 805, "HAS_MODERATOR");
    rc |= count_query("MATCH (:Forum)-[:HAS_MEMBER]->(:Person) RETURN count(*)", 3584, "HAS_MEMBER");
    rc |= count_query("MATCH (:Forum)-[:HAS_TAG]->(:Tag) RETURN count(*)", 5360, "FORUM_HAS_TAG");
    rc |= count_query("MATCH (:Forum)-[:CONTAINER_OF]->(:Post) RETURN count(*)", 5924, "CONTAINER_OF");
    rc |= count_query("MATCH (:Post)-[:HAS_CREATOR]->(:Person) RETURN count(*)", 5924, "POST_CREATOR");
    rc |= count_query("MATCH (:Post)-[:IS_LOCATED_IN]->(:Place) RETURN count(*)", 5924, "POST_LOCATED");
    rc |= count_query("MATCH (:Post)-[:HAS_TAG]->(:Tag) RETURN count(*)", 683, "POST_HAS_TAG");
    rc |= count_query("MATCH (:Comment)-[:HAS_CREATOR]->(:Person) RETURN count(*)", 2218, "COMMENT_CREATOR");
    rc |= count_query("MATCH (:Comment)-[:IS_LOCATED_IN]->(:Place) RETURN count(*)", 2218, "COMMENT_LOCATED");
    rc |= count_query("MATCH (:Comment)-[:HAS_TAG]->(:Tag) RETURN count(*)", 2553, "COMMENT_HAS_TAG");
    rc |= count_query("MATCH (:Comment)-[:REPLY_OF]->(:Comment) RETURN count(*)", 1109, "REPLY_COMMENT");
    rc |= count_query("MATCH (:Comment)-[:REPLY_OF]->(:Post) RETURN count(*)", 1109, "REPLY_POST");
    return rc;
}

int main(int argc, char **argv)
{
    const char *root = argc > 1 ? argv[1] : "/tmp/ldbc-snb-interactive-v1/cypher/test-data";
    const char *graph = argc > 2 ? argv[2] : "g_m12";
    char sql[128];

    if (snb_conn_open(&g_conn) != 0) {
        return 1;
    }
    snprintf(sql, sizeof(sql), "USE GRAPH %s", graph);
    if (snb_conn_exec(g_conn, sql) != 0) {
        fail("USE GRAPH");
        snb_conn_close(g_conn);
        return 1;
    }
    if (load_places(root) != 0 || load_orgs(root) != 0 ||
        load_named(root, "vanilla/static/tagclass_0_0.csv", "TagClass") != 0 ||
        load_named(root, "vanilla/static/tag_0_0.csv", "Tag") != 0 || load_persons(root) != 0 ||
        load_forums(root) != 0 || load_posts(root) != 0 || load_comments(root) != 0) {
        snb_conn_close(g_conn);
        return 1;
    }
    if (load_edges(root, "vanilla/static/place_isPartOf_place_0_0.csv",
            "MATCH (a:Place {id: $src}), (b:Place {id: $dst}) CREATE (a)-[:IS_PART_OF]->(b)", 0) != 0 ||
        load_edges(root, "vanilla/static/organisation_isLocatedIn_place_0_0.csv",
            "MATCH (a:Organisation {id: $src}), (b:Place {id: $dst}) CREATE (a)-[:IS_LOCATED_IN]->(b)", 0) != 0 ||
        load_edges(root, "vanilla/static/tag_hasType_tagclass_0_0.csv",
            "MATCH (a:Tag {id: $src}), (b:TagClass {id: $dst}) CREATE (a)-[:HAS_TYPE]->(b)", 0) != 0 ||
        load_edges(root, "vanilla/static/tagclass_isSubclassOf_tagclass_0_0.csv",
            "MATCH (a:TagClass {id: $src}), (b:TagClass {id: $dst}) CREATE (a)-[:IS_SUBCLASS_OF]->(b)", 0) != 0 ||
        load_edges(root, "vanilla/dynamic/person_isLocatedIn_place_0_0.csv",
            "MATCH (a:Person {id: $src}), (b:Place {id: $dst}) CREATE (a)-[:IS_LOCATED_IN]->(b)", 0) != 0 ||
        load_edges(root, "vanilla/dynamic/person_hasInterest_tag_0_0.csv",
            "MATCH (a:Person {id: $src}), (b:Tag {id: $dst}) CREATE (a)-[:HAS_INTEREST]->(b)", 0) != 0 ||
        load_edges(root, "vanilla/dynamic/person_knows_person_0_0.csv",
            "MATCH (a:Person {id: $src}), (b:Person {id: $dst}) CREATE (a)-[:KNOWS {creationDate: $prop}]->(b)", 1) != 0 ||
        load_edges(root, "vanilla/dynamic/person_studyAt_organisation_0_0.csv",
            "MATCH (a:Person {id: $src}), (b:Organisation {id: $dst}) CREATE (a)-[:STUDY_AT {classYear: $prop}]->(b)",
            1) != 0 ||
        load_edges(root, "vanilla/dynamic/person_workAt_organisation_0_0.csv",
            "MATCH (a:Person {id: $src}), (b:Organisation {id: $dst}) CREATE (a)-[:WORK_AT {workFrom: $prop}]->(b)",
            1) != 0 ||
        load_edges(root, "vanilla/dynamic/person_likes_post_0_0.csv",
            "MATCH (a:Person {id: $src}), (b:Post {id: $dst}) CREATE (a)-[:LIKES {creationDate: $prop}]->(b)", 1) != 0 ||
        load_edges(root, "vanilla/dynamic/person_likes_comment_0_0.csv",
            "MATCH (a:Person {id: $src}), (b:Comment {id: $dst}) CREATE (a)-[:LIKES {creationDate: $prop}]->(b)", 1) !=
            0 ||
        load_edges(root, "vanilla/dynamic/forum_hasModerator_person_0_0.csv",
            "MATCH (a:Forum {id: $src}), (b:Person {id: $dst}) CREATE (a)-[:HAS_MODERATOR]->(b)", 0) != 0 ||
        load_edges(root, "vanilla/dynamic/forum_hasMember_person_0_0.csv",
            "MATCH (a:Forum {id: $src}), (b:Person {id: $dst}) CREATE (a)-[:HAS_MEMBER {joinDate: $prop}]->(b)", 1) !=
            0 ||
        load_edges(root, "vanilla/dynamic/forum_hasTag_tag_0_0.csv",
            "MATCH (a:Forum {id: $src}), (b:Tag {id: $dst}) CREATE (a)-[:HAS_TAG]->(b)", 0) != 0 ||
        load_edges(root, "vanilla/dynamic/forum_containerOf_post_0_0.csv",
            "MATCH (a:Forum {id: $src}), (b:Post {id: $dst}) CREATE (a)-[:CONTAINER_OF]->(b)", 0) != 0 ||
        load_edges(root, "vanilla/dynamic/post_hasCreator_person_0_0.csv",
            "MATCH (a:Post {id: $src}), (b:Person {id: $dst}) CREATE (a)-[:HAS_CREATOR]->(b)", 0) != 0 ||
        load_edges(root, "vanilla/dynamic/post_isLocatedIn_place_0_0.csv",
            "MATCH (a:Post {id: $src}), (b:Place {id: $dst}) CREATE (a)-[:IS_LOCATED_IN]->(b)", 0) != 0 ||
        load_edges(root, "vanilla/dynamic/post_hasTag_tag_0_0.csv",
            "MATCH (a:Post {id: $src}), (b:Tag {id: $dst}) CREATE (a)-[:HAS_TAG]->(b)", 0) != 0 ||
        load_edges(root, "vanilla/dynamic/comment_hasCreator_person_0_0.csv",
            "MATCH (a:Comment {id: $src}), (b:Person {id: $dst}) CREATE (a)-[:HAS_CREATOR]->(b)", 0) != 0 ||
        load_edges(root, "vanilla/dynamic/comment_isLocatedIn_place_0_0.csv",
            "MATCH (a:Comment {id: $src}), (b:Place {id: $dst}) CREATE (a)-[:IS_LOCATED_IN]->(b)", 0) != 0 ||
        load_edges(root, "vanilla/dynamic/comment_hasTag_tag_0_0.csv",
            "MATCH (a:Comment {id: $src}), (b:Tag {id: $dst}) CREATE (a)-[:HAS_TAG]->(b)", 0) != 0 ||
        load_edges(root, "vanilla/dynamic/comment_replyOf_comment_0_0.csv",
            "MATCH (a:Comment {id: $src}), (b:Comment {id: $dst}) CREATE (a)-[:REPLY_OF]->(b)", 0) != 0 ||
        load_edges(root, "vanilla/dynamic/comment_replyOf_post_0_0.csv",
            "MATCH (a:Comment {id: $src}), (b:Post {id: $dst}) CREATE (a)-[:REPLY_OF]->(b)", 0) != 0) {
        snb_conn_close(g_conn);
        return 1;
    }
    if (snb_conn_exec(g_conn, "COMMIT") != 0) {
        fail("COMMIT");
        snb_conn_close(g_conn);
        return 1;
    }
    if (check_counts() != 0) {
        fprintf(stderr, "load counts do not match CSV row counts\n");
        snb_conn_close(g_conn);
        return 1;
    }
    printf("load ok\n");
    snb_conn_close(g_conn);
    return 0;
}
