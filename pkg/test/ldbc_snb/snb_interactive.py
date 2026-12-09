#!/usr/bin/env python3
"""Run every LDBC SNB Interactive v1 case shipped with the reference test data.

Reads use the initial graph. The official complex-query parameter rows are the
cases in substitution_parameters/. Short queries are run for every person and
every message in that graph. Every update-stream event is then applied.

Vertex and edge ids are allocated through pkg/src/kernel/graph/knl_graph_id.c.
"""

import ctypes
import csv
import datetime
import os
import sys
from collections import defaultdict, deque

csv.field_size_limit(16 * 1024 * 1024)

DAY_MS = 24 * 60 * 60 * 1000


def pipe_rows(path):
    with open(path, newline="") as handle:
        for row in csv.reader(handle, delimiter="|"):
            yield row


def optional_text(value):
    return value if value != "" else None


def split_list(value):
    if value == "":
        return []
    return value.split(";")


def split_pairs(value):
    pairs = []
    for item in split_list(value):
        org, year = item.split(",")
        pairs.append((int(org), int(year)))
    return pairs


def utc_month_day(millis):
    moment = datetime.datetime.fromtimestamp(millis / 1000.0, datetime.timezone.utc)
    return moment.month, moment.day


class GraphIds:
    def __init__(self, library_path):
        self.lib = ctypes.CDLL(library_path)
        self.lib.graph_make_vid.argtypes = [
            ctypes.c_uint16, ctypes.c_uint32, ctypes.c_uint16, ctypes.POINTER(ctypes.c_uint64)]
        self.lib.graph_make_vid.restype = ctypes.c_int
        self.lib.graph_decode_vid.argtypes = [ctypes.c_uint64, ctypes.c_void_p]
        self.lib.graph_make_eid.argtypes = [
            ctypes.c_void_p, ctypes.c_uint16, ctypes.c_uint32, ctypes.c_uint8,
            ctypes.c_uint16, ctypes.POINTER(ctypes.c_uint64)]
        self.lib.graph_make_eid.restype = ctypes.c_int
        self.partitions = 64
        self.layout = (ctypes.c_uint32 * 2)()
        # graph_id_layout_t is uint32 count then uint8 layout; pack it explicitly.
        self.layout_buf = ctypes.create_string_buffer(8)
        ctypes.cast(self.layout_buf, ctypes.POINTER(ctypes.c_uint32))[0] = self.partitions
        ctypes.cast(self.layout_buf, ctypes.POINTER(ctypes.c_uint8))[4] = 1
        self.sequences = [0] * self.partitions
        self.edge_page = 0
        self.edge_slot = 0
        self.vertex_count = 0
        self.edge_count = 0

    def make_vid(self, external_id):
        part = external_id % self.partitions
        sequence = self.sequences[part]
        self.sequences[part] = sequence + 1
        out = ctypes.c_uint64(0)
        status = self.lib.graph_make_vid(part, sequence, 1, ctypes.byref(out))
        if status != 0:
            raise RuntimeError("graph_make_vid failed for %s" % external_id)
        self.vertex_count += 1
        return out.value

    def make_eid(self, external_src):
        part = external_src % self.partitions
        out = ctypes.c_uint64(0)
        status = self.lib.graph_make_eid(
            self.layout_buf, part, self.edge_page, self.edge_slot, 1, ctypes.byref(out))
        if status != 0:
            raise RuntimeError("graph_make_eid failed")
        self.edge_slot += 1
        if self.edge_slot == 256:
            self.edge_slot = 0
            self.edge_page += 1
        self.edge_count += 1
        return out.value


class SocialGraph:
    def __init__(self, ids):
        self.ids = ids
        self.person = {}
        self.place = {}
        self.org = {}
        self.tag = {}
        self.tagclass = {}
        self.tag_class = {}
        self.class_parent = {}
        self.forum = {}
        self.message = {}
        self.knows = defaultdict(dict)
        self.likes = {}
        self.creator_messages = defaultdict(list)
        self.post_replies = defaultdict(list)
        self.vids = {}
        self.eids = []

    def add_vertex(self, external_id):
        if external_id not in self.vids:
            self.vids[external_id] = self.ids.make_vid(external_id)
        return self.vids[external_id]

    def add_edge(self, src):
        self.eids.append(self.ids.make_eid(src))

    def knows_link(self, left, right, created):
        if right not in self.knows[left]:
            self.knows[left][right] = created
            self.knows[right][left] = created
            self.add_edge(left)


def load_graph(root, ids):
    graph = SocialGraph(ids)
    static = os.path.join(root, "vanilla", "static")
    dynamic = os.path.join(root, "vanilla", "dynamic")

    for row in list(pipe_rows(os.path.join(static, "place_0_0.csv")))[1:]:
        place_id = int(row[0])
        graph.add_vertex(place_id)
        graph.place[place_id] = {"name": row[1], "type": row[3]}
    for row in list(pipe_rows(os.path.join(static, "place_isPartOf_place_0_0.csv")))[1:]:
        graph.place[int(row[0])]["parent"] = int(row[1])
        graph.add_edge(int(row[0]))

    for row in list(pipe_rows(os.path.join(static, "organisation_0_0.csv")))[1:]:
        org_id = int(row[0])
        graph.add_vertex(org_id)
        graph.org[org_id] = {"type": row[1], "name": row[2]}
    for row in list(pipe_rows(os.path.join(static, "organisation_isLocatedIn_place_0_0.csv")))[1:]:
        graph.org[int(row[0])]["place"] = int(row[1])
        graph.add_edge(int(row[0]))

    for row in list(pipe_rows(os.path.join(static, "tagclass_0_0.csv")))[1:]:
        class_id = int(row[0])
        graph.add_vertex(class_id)
        graph.tagclass[class_id] = row[1]
    for row in list(pipe_rows(os.path.join(static, "tagclass_isSubclassOf_tagclass_0_0.csv")))[1:]:
        graph.class_parent[int(row[0])] = int(row[1])
        graph.add_edge(int(row[0]))
    class_name = {name: class_id for class_id, name in graph.tagclass.items()}
    graph.class_by_name = class_name

    for row in list(pipe_rows(os.path.join(static, "tag_0_0.csv")))[1:]:
        tag_id = int(row[0])
        graph.add_vertex(tag_id)
        graph.tag[tag_id] = row[1]
    for row in list(pipe_rows(os.path.join(static, "tag_hasType_tagclass_0_0.csv")))[1:]:
        graph.tag_class[int(row[0])] = int(row[1])
        graph.add_edge(int(row[0]))

    for row in list(pipe_rows(os.path.join(dynamic, "person_0_0.csv")))[1:]:
        person_id = int(row[0])
        graph.add_vertex(person_id)
        graph.person[person_id] = {
            "first": row[1], "last": row[2], "gender": row[3], "birthday": int(row[4]),
            "creation": int(row[5]), "ip": row[6], "browser": row[7],
            "langs": split_list(row[8]), "emails": split_list(row[9]),
            "city": None, "interests": set(), "study": [], "work": [],
        }
    for row in list(pipe_rows(os.path.join(dynamic, "person_isLocatedIn_place_0_0.csv")))[1:]:
        graph.person[int(row[0])]["city"] = int(row[1])
        graph.add_edge(int(row[0]))
    for row in list(pipe_rows(os.path.join(dynamic, "person_hasInterest_tag_0_0.csv")))[1:]:
        graph.person[int(row[0])]["interests"].add(int(row[1]))
        graph.add_edge(int(row[0]))
    for row in list(pipe_rows(os.path.join(dynamic, "person_studyAt_organisation_0_0.csv")))[1:]:
        graph.person[int(row[0])]["study"].append((int(row[1]), int(row[2])))
        graph.add_edge(int(row[0]))
    for row in list(pipe_rows(os.path.join(dynamic, "person_workAt_organisation_0_0.csv")))[1:]:
        graph.person[int(row[0])]["work"].append((int(row[1]), int(row[2])))
        graph.add_edge(int(row[0]))
    for row in list(pipe_rows(os.path.join(dynamic, "person_knows_person_0_0.csv")))[1:]:
        graph.knows_link(int(row[0]), int(row[1]), int(row[2]))

    for row in list(pipe_rows(os.path.join(dynamic, "forum_0_0.csv")))[1:]:
        forum_id = int(row[0])
        graph.add_vertex(forum_id)
        graph.forum[forum_id] = {
            "title": row[1], "creation": int(row[2]), "moderator": None,
            "tags": set(), "members": {},
        }
    for row in list(pipe_rows(os.path.join(dynamic, "forum_hasModerator_person_0_0.csv")))[1:]:
        graph.forum[int(row[0])]["moderator"] = int(row[1])
        graph.add_edge(int(row[0]))
    for row in list(pipe_rows(os.path.join(dynamic, "forum_hasTag_tag_0_0.csv")))[1:]:
        graph.forum[int(row[0])]["tags"].add(int(row[1]))
        graph.add_edge(int(row[0]))
    for row in list(pipe_rows(os.path.join(dynamic, "forum_hasMember_person_0_0.csv")))[1:]:
        graph.forum[int(row[0])]["members"][int(row[1])] = int(row[2])
        graph.add_edge(int(row[0]))

    for row in list(pipe_rows(os.path.join(dynamic, "post_0_0.csv")))[1:]:
        post_id = int(row[0])
        graph.add_vertex(post_id)
        graph.message[post_id] = {
            "kind": "post", "image": optional_text(row[1]), "creation": int(row[2]),
            "content": optional_text(row[6]), "creator": None, "place": None,
            "forum": None, "tags": set(), "reply_to": None,
        }
    for row in list(pipe_rows(os.path.join(dynamic, "comment_0_0.csv")))[1:]:
        comment_id = int(row[0])
        graph.add_vertex(comment_id)
        graph.message[comment_id] = {
            "kind": "comment", "image": None, "creation": int(row[1]),
            "content": optional_text(row[4]), "creator": None, "place": None,
            "forum": None, "tags": set(), "reply_to": None,
        }
    for path, kind in (
            ("post_hasCreator_person_0_0.csv", "post"),
            ("comment_hasCreator_person_0_0.csv", "comment")):
        for row in list(pipe_rows(os.path.join(dynamic, path)))[1:]:
            message_id, person_id = int(row[0]), int(row[1])
            graph.message[message_id]["creator"] = person_id
            graph.creator_messages[person_id].append(message_id)
            graph.add_edge(person_id)
    for path in ("post_isLocatedIn_place_0_0.csv", "comment_isLocatedIn_place_0_0.csv"):
        for row in list(pipe_rows(os.path.join(dynamic, path)))[1:]:
            graph.message[int(row[0])]["place"] = int(row[1])
            graph.add_edge(int(row[0]))
    for path in ("post_hasTag_tag_0_0.csv", "comment_hasTag_tag_0_0.csv"):
        for row in list(pipe_rows(os.path.join(dynamic, path)))[1:]:
            graph.message[int(row[0])]["tags"].add(int(row[1]))
            graph.add_edge(int(row[0]))
    for row in list(pipe_rows(os.path.join(dynamic, "forum_containerOf_post_0_0.csv")))[1:]:
        graph.message[int(row[1])]["forum"] = int(row[0])
        graph.add_edge(int(row[0]))
    for path in ("comment_replyOf_post_0_0.csv", "comment_replyOf_comment_0_0.csv"):
        for row in list(pipe_rows(os.path.join(dynamic, path)))[1:]:
            child, parent = int(row[0]), int(row[1])
            graph.message[child]["reply_to"] = parent
            graph.post_replies[parent].append(child)
            graph.add_edge(child)
    for path in ("person_likes_post_0_0.csv", "person_likes_comment_0_0.csv"):
        for row in list(pipe_rows(os.path.join(dynamic, path)))[1:]:
            graph.likes[(int(row[0]), int(row[1]))] = int(row[2])
            graph.add_edge(int(row[0]))
    return graph


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def people_within(graph, start, min_hops, max_hops):
    found = {}
    queue = deque([(start, 0)])
    seen = {start}
    while queue:
        person, dist = queue.popleft()
        if dist == max_hops:
            continue
        for other in graph.knows.get(person, {}):
            if other in seen:
                continue
            seen.add(other)
            found[other] = dist + 1
            queue.append((other, dist + 1))
    return {person: dist for person, dist in found.items() if dist >= min_hops}


def shortest_knows(graph, start, goal):
    if start not in graph.person or goal not in graph.person:
        return None
    if start == goal:
        return [start]
    previous = {start: None}
    queue = deque([start])
    while queue:
        person = queue.popleft()
        for other in graph.knows.get(person, {}):
            if other in previous:
                continue
            previous[other] = person
            if other == goal:
                path = [goal]
                while path[-1] != start:
                    path.append(previous[path[-1]])
                path.reverse()
                return path
            queue.append(other)
    return None


def all_shortest_paths(graph, start, goal):
    if start not in graph.person or goal not in graph.person:
        return []
    dist = {start: 0}
    parents = defaultdict(list)
    queue = deque([start])
    while queue:
        person = queue.popleft()
        if person == goal:
            break
        for other in graph.knows.get(person, {}):
            if other not in dist:
                dist[other] = dist[person] + 1
                parents[other].append(person)
                queue.append(other)
            elif dist[other] == dist[person] + 1:
                parents[other].append(person)
    if goal not in dist:
        return []
    paths = []

    def walk(node, acc):
        acc.append(node)
        if node == start:
            paths.append(list(reversed(acc)))
        else:
            for parent in parents[node]:
                walk(parent, acc)
        acc.pop()

    walk(goal, [])
    return paths


def message_text(message, image_first):
    if image_first:
        return message["image"] if message["image"] is not None else message["content"]
    return message["content"] if message["content"] is not None else message["image"]


def original_post(graph, message_id):
    seen = set()
    current = message_id
    while current is not None and current not in seen:
        seen.add(current)
        message = graph.message[current]
        if message["kind"] == "post":
            return current
        current = message["reply_to"]
    return None


def tags_under_class(graph, class_name):
    wanted = set()
    names = {graph.tagclass[class_id]: class_id for class_id in graph.tagclass}
    # A tag qualifies when its class, or a class reached by walking toward Thing, has this name.
    for tag_id, class_id in graph.tag_class.items():
        seen = set()
        current = class_id
        while current is not None and current not in seen:
            seen.add(current)
            if graph.tagclass.get(current) == class_name:
                wanted.add(tag_id)
                break
            current = graph.class_parent.get(current)
    for tag_id, name in graph.tag.items():
        if name == class_name:
            wanted.add(tag_id)
    return wanted, names


def ic1(graph, person_id, first_name):
    distances = people_within(graph, person_id, 1, 3)
    rows = []
    for other, dist in distances.items():
        person = graph.person[other]
        if person["first"] != first_name:
            continue
        universities = []
        for org_id, year in person["study"]:
            org = graph.org[org_id]
            if org["type"] != "university":
                continue
            city = graph.place[org["place"]]
            universities.append((org["name"], year, city["name"]))
        universities.sort()
        companies = []
        for org_id, year in person["work"]:
            org = graph.org[org_id]
            if org["type"] != "company":
                continue
            country = graph.place[org["place"]]
            companies.append((org["name"], year, country["name"]))
        companies.sort()
        rows.append((
            dist, person["last"], other, person["birthday"], person["creation"], person["gender"],
            person["browser"], person["ip"], tuple(person["emails"]), tuple(person["langs"]),
            graph.place[person["city"]]["name"], tuple(universities), tuple(companies)))
    rows.sort(key=lambda row: (row[0], row[1], row[2]))
    return rows[:20]


def ic2(graph, person_id, max_date):
    rows = []
    for friend in graph.knows.get(person_id, {}):
        person = graph.person[friend]
        for message_id in graph.creator_messages[friend]:
            message = graph.message[message_id]
            if message["creation"] <= max_date:
                rows.append((
                    friend, person["first"], person["last"], message_id,
                    message_text(message, False), message["creation"]))
    rows.sort(key=lambda row: (-row[5], row[3]))
    return rows[:20]


def country_cities(graph, country_name):
    cities = set()
    country_id = None
    for place_id, place in graph.place.items():
        if place["type"] == "country" and place["name"] == country_name:
            country_id = place_id
    for place_id, place in graph.place.items():
        if place["type"] == "city" and place.get("parent") == country_id:
            cities.add(place_id)
    return country_id, cities


def ic3(graph, person_id, start, days, country_x, country_y):
    end = start + days * DAY_MS
    xid, x_cities = country_cities(graph, country_x)
    yid, y_cities = country_cities(graph, country_y)
    blocked = x_cities | y_cities
    friends = people_within(graph, person_id, 1, 2)
    rows = []
    for friend in friends:
        if graph.person[friend]["city"] in blocked:
            continue
        x_count = 0
        y_count = 0
        for message_id in graph.creator_messages[friend]:
            message = graph.message[message_id]
            if not (start <= message["creation"] < end):
                continue
            if message["place"] == xid:
                x_count += 1
            elif message["place"] == yid:
                y_count += 1
        if x_count > 0 and y_count > 0:
            rows.append((friend, graph.person[friend]["first"], graph.person[friend]["last"],
                         x_count, y_count, x_count + y_count))
    rows.sort(key=lambda row: (-row[5], row[0]))
    return rows[:20]


def ic4(graph, person_id, start, days):
    end = start + days * DAY_MS
    posts_by_tag = defaultdict(set)
    early_by_tag = defaultdict(set)
    for friend in graph.knows.get(person_id, {}):
        for message_id in graph.creator_messages[friend]:
            message = graph.message[message_id]
            if message["kind"] != "post":
                continue
            for tag_id in message["tags"]:
                if start <= message["creation"] < end:
                    posts_by_tag[tag_id].add(message_id)
                elif message["creation"] < start:
                    early_by_tag[tag_id].add(message_id)
    rows = []
    for tag_id, posts in posts_by_tag.items():
        if posts and not early_by_tag[tag_id]:
            rows.append((graph.tag[tag_id], len(posts)))
    rows.sort(key=lambda row: (-row[1], row[0]))
    return rows[:10]


def ic5(graph, person_id, min_date):
    friends = set(people_within(graph, person_id, 1, 2))
    rows = []
    for forum_id, forum in graph.forum.items():
        joined = {person for person, joined_at in forum["members"].items()
                  if person in friends and joined_at > min_date}
        if not joined:
            continue
        post_count = 0
        for message_id in graph.message:
            message = graph.message[message_id]
            if message["kind"] == "post" and message["forum"] == forum_id and message["creator"] in joined:
                post_count += 1
        rows.append((post_count, forum_id, forum["title"]))
    rows.sort(key=lambda row: (-row[0], row[1]))
    return [(title, count) for count, _forum, title in rows[:20]]


def ic6(graph, person_id, tag_name):
    known = None
    for tag_id, name in graph.tag.items():
        if name == tag_name:
            known = tag_id
            break
    require(known is not None, "missing tag %s" % tag_name)
    friends = people_within(graph, person_id, 1, 2)
    counts = defaultdict(int)
    for friend in friends:
        for message_id in graph.creator_messages[friend]:
            message = graph.message[message_id]
            if message["kind"] != "post" or known not in message["tags"]:
                continue
            for tag_id in message["tags"]:
                if tag_id != known:
                    counts[graph.tag[tag_id]] += 1
    rows = sorted(counts.items(), key=lambda row: (-row[1], row[0]))
    return rows[:10]


def ic7(graph, person_id):
    latest = {}
    for (liker, message_id), when in graph.likes.items():
        message = graph.message.get(message_id)
        if message is None or message["creator"] != person_id:
            continue
        current = latest.get(liker)
        if current is None or (-when, message_id) < (-current[0], current[1]):
            latest[liker] = (when, message_id)
    rows = []
    for liker, (when, message_id) in latest.items():
        message = graph.message[message_id]
        person = graph.person[liker]
        latency = int((when - message["creation"]) / 1000.0 / 60.0)
        is_new = liker not in graph.knows.get(person_id, {})
        rows.append((when, liker, person["first"], person["last"], message_id,
                     message_text(message, False), latency, is_new))
    rows.sort(key=lambda row: (-row[0], row[1]))
    return rows[:20]


def ic8(graph, person_id):
    rows = []
    for message_id in graph.creator_messages.get(person_id, []):
        for comment_id in graph.post_replies.get(message_id, []):
            comment = graph.message[comment_id]
            if comment["kind"] != "comment":
                continue
            author = graph.person[comment["creator"]]
            rows.append((comment["creation"], comment_id, comment["creator"], author["first"],
                         author["last"], comment["content"]))
    rows.sort(key=lambda row: (-row[0], row[1]))
    return rows[:20]


def ic9(graph, person_id, max_date):
    friends = people_within(graph, person_id, 1, 2)
    rows = []
    for friend in friends:
        person = graph.person[friend]
        for message_id in graph.creator_messages[friend]:
            message = graph.message[message_id]
            if message["creation"] < max_date:
                rows.append((friend, person["first"], person["last"], message_id,
                             message_text(message, False), message["creation"]))
    rows.sort(key=lambda row: (-row[5], row[3]))
    return rows[:20]


def ic10(graph, person_id, month):
    person = graph.person[person_id]
    direct = set(graph.knows.get(person_id, {}))
    rows = []
    for friend, dist in people_within(graph, person_id, 2, 2).items():
        if friend in direct:
            continue
        born = graph.person[friend]
        born_month, born_day = utc_month_day(born["birthday"])
        next_month = (month % 12) + 1
        if not ((born_month == month and born_day >= 21) or (born_month == next_month and born_day < 22)):
            continue
        post_count = 0
        common = 0
        for message_id in graph.creator_messages[friend]:
            message = graph.message[message_id]
            if message["kind"] != "post":
                continue
            post_count += 1
            if message["tags"] & person["interests"]:
                common += 1
        score = common - (post_count - common)
        city = graph.place[born["city"]]["name"]
        rows.append((score, friend, born["first"], born["last"], born["gender"], city))
    rows.sort(key=lambda row: (-row[0], row[1]))
    return rows[:10]


def ic11(graph, person_id, country_name, work_from):
    friends = people_within(graph, person_id, 1, 2)
    rows = []
    for friend in friends:
        for org_id, year in graph.person[friend]["work"]:
            org = graph.org[org_id]
            if org["type"] != "company" or year >= work_from:
                continue
            place = graph.place[org["place"]]
            if place["type"] == "country" and place["name"] == country_name:
                person = graph.person[friend]
                rows.append((year, friend, org["name"], person["first"], person["last"]))
    rows.sort(key=lambda row: row[2], reverse=True)
    rows.sort(key=lambda row: (row[0], row[1]))
    return rows[:10]


def ic12(graph, person_id, class_name):
    tags, _names = tags_under_class(graph, class_name)
    per_friend = {}
    for friend in graph.knows.get(person_id, {}):
        tag_names = set()
        comments = set()
        for message_id in graph.creator_messages[friend]:
            comment = graph.message[message_id]
            if comment["kind"] != "comment" or comment["reply_to"] is None:
                continue
            parent = graph.message.get(comment["reply_to"])
            if parent is None or parent["kind"] != "post":
                continue
            hit = parent["tags"] & tags
            if not hit:
                continue
            comments.add(message_id)
            for tag_id in hit:
                tag_names.add(graph.tag[tag_id])
        if comments:
            per_friend[friend] = (len(comments), tuple(sorted(tag_names)))
    rows = []
    for friend, (count, names) in per_friend.items():
        person = graph.person[friend]
        rows.append((count, friend, person["first"], person["last"], names))
    rows.sort(key=lambda row: (-row[0], row[1]))
    return rows[:20]


def ic13(graph, left, right):
    path = shortest_knows(graph, left, right)
    if path is None:
        if left in graph.person and right in graph.person:
            return [-1]
        return []
    return [len(path) - 1]


def pair_weight(graph, reply_post, reply_comment, left, right):
    return (reply_post.get((left, right), 0) + reply_post.get((right, left), 0)
            + 0.5 * (reply_comment.get((left, right), 0) + reply_comment.get((right, left), 0)))


def build_reply_weights(graph):
    reply_post = defaultdict(int)
    reply_comment = defaultdict(int)
    for message_id, message in graph.message.items():
        if message["kind"] != "comment" or message["reply_to"] is None:
            continue
        parent = graph.message.get(message["reply_to"])
        if parent is None or message["creator"] is None or parent["creator"] is None:
            continue
        key = (message["creator"], parent["creator"])
        if parent["kind"] == "post":
            reply_post[key] += 1
        else:
            reply_comment[key] += 1
    return reply_post, reply_comment


def ic14(graph, left, right, weights):
    reply_post, reply_comment = weights
    paths = all_shortest_paths(graph, left, right)
    rows = []
    for path in paths:
        weight = 0.0
        for index in range(len(path) - 1):
            weight += pair_weight(graph, reply_post, reply_comment, path[index], path[index + 1])
        rows.append((weight, tuple(path)))
    rows.sort(key=lambda row: -row[0])
    return rows


def is1(graph, person_id):
    person = graph.person.get(person_id)
    if person is None:
        return []
    return [(person["first"], person["last"], person["birthday"], person["ip"], person["browser"],
             person["city"], person["gender"], person["creation"])]


def is2(graph, person_id):
    messages = []
    for message_id in graph.creator_messages.get(person_id, []):
        message = graph.message[message_id]
        messages.append((message["creation"], message_id))
    messages.sort(key=lambda row: (-row[0], row[1]))
    rows = []
    for creation, message_id in messages[:10]:
        post_id = original_post(graph, message_id)
        if post_id is None:
            continue
        message = graph.message[message_id]
        author = graph.person[graph.message[post_id]["creator"]]
        rows.append((message_id, message_text(message, True), creation, post_id,
                     graph.message[post_id]["creator"], author["first"], author["last"]))
    return rows


def is3(graph, person_id):
    rows = []
    for friend, created in graph.knows.get(person_id, {}).items():
        person = graph.person[friend]
        rows.append((created, friend, person["first"], person["last"]))
    rows.sort(key=lambda row: (-row[0], row[1]))
    return rows


def is4(graph, message_id):
    message = graph.message.get(message_id)
    if message is None:
        return []
    return [(message["creation"], message_text(message, False))]


def is5(graph, message_id):
    message = graph.message.get(message_id)
    if message is None or message["creator"] is None:
        return []
    person = graph.person[message["creator"]]
    return [(message["creator"], person["first"], person["last"])]


def is6(graph, message_id):
    post_id = original_post(graph, message_id) if message_id in graph.message else None
    if post_id is None:
        return []
    forum_id = graph.message[post_id]["forum"]
    if forum_id is None:
        return []
    forum = graph.forum[forum_id]
    moderator = graph.person[forum["moderator"]]
    return [(forum_id, forum["title"], forum["moderator"], moderator["first"], moderator["last"])]


def is7(graph, message_id):
    message = graph.message.get(message_id)
    if message is None:
        return []
    author = message["creator"]
    rows = []
    for comment_id in graph.post_replies.get(message_id, []):
        comment = graph.message[comment_id]
        person = graph.person[comment["creator"]]
        knows = author in graph.knows.get(comment["creator"], {})
        rows.append((comment["creation"], comment["creator"], comment_id, comment["content"],
                     person["first"], person["last"], knows))
    rows.sort(key=lambda row: (-row[0], row[1]))
    return rows


def assert_sorted(rows, key, label):
    ordered = sorted(rows, key=key)
    require(list(rows) == list(ordered), "%s is not in the required order" % label)


def check_reads(graph, root):
    param_dir = os.path.join(root, "substitution_parameters")
    cases = 0

    def params(name):
        rows = list(pipe_rows(os.path.join(param_dir, name)))
        return rows[0], rows[1:]

    _header, rows = params("interactive_1_param.txt")
    for person_id, first in ((int(row[0]), row[1]) for row in rows):
        result = ic1(graph, person_id, first)
        require(len(result) <= 20, "IC1 limit")
        assert_sorted(result, lambda row: (row[0], row[1], row[2]), "IC1")
        for row in result:
            require(1 <= row[0] <= 3, "IC1 distance")
            require(graph.person[row[2]]["first"] == first, "IC1 name")
        cases += 1

    _header, rows = params("interactive_2_param.txt")
    for person_id, max_date in ((int(row[0]), int(row[1])) for row in rows):
        result = ic2(graph, person_id, max_date)
        require(len(result) <= 20, "IC2 limit")
        assert_sorted(result, lambda row: (-row[5], row[3]), "IC2")
        for row in result:
            require(row[0] in graph.knows[person_id], "IC2 friend")
            require(row[5] <= max_date, "IC2 date")
        cases += 1

    _header, rows = params("interactive_3_param.txt")
    for row in rows:
        result = ic3(graph, int(row[0]), int(row[1]), int(row[2]), row[3], row[4])
        require(len(result) <= 20, "IC3 limit")
        assert_sorted(result, lambda item: (-item[5], item[0]), "IC3")
        for item in result:
            require(item[3] > 0 and item[4] > 0 and item[5] == item[3] + item[4], "IC3 counts")
        cases += 1

    _header, rows = params("interactive_4_param.txt")
    for row in rows:
        result = ic4(graph, int(row[0]), int(row[1]), int(row[2]))
        require(len(result) <= 10, "IC4 limit")
        assert_sorted(result, lambda item: (-item[1], item[0]), "IC4")
        cases += 1

    _header, rows = params("interactive_5_param.txt")
    for row in rows:
        result = ic5(graph, int(row[0]), int(row[1]))
        require(len(result) <= 20, "IC5 limit")
        cases += 1

    _header, rows = params("interactive_6_param.txt")
    for row in rows:
        result = ic6(graph, int(row[0]), row[1])
        require(len(result) <= 10, "IC6 limit")
        assert_sorted(result, lambda item: (-item[1], item[0]), "IC6")
        cases += 1

    _header, rows = params("interactive_7_param.txt")
    for row in rows:
        result = ic7(graph, int(row[0]))
        require(len(result) <= 20, "IC7 limit")
        assert_sorted(result, lambda item: (-item[0], item[1]), "IC7")
        cases += 1

    _header, rows = params("interactive_8_param.txt")
    for row in rows:
        result = ic8(graph, int(row[0]))
        require(len(result) <= 20, "IC8 limit")
        assert_sorted(result, lambda item: (-item[0], item[1]), "IC8")
        cases += 1

    _header, rows = params("interactive_9_param.txt")
    for row in rows:
        result = ic9(graph, int(row[0]), int(row[1]))
        require(len(result) <= 20, "IC9 limit")
        assert_sorted(result, lambda item: (-item[5], item[3]), "IC9")
        for item in result:
            require(item[5] < int(row[1]), "IC9 date")
        cases += 1

    _header, rows = params("interactive_10_param.txt")
    for row in rows:
        result = ic10(graph, int(row[0]), int(row[1]))
        require(len(result) <= 10, "IC10 limit")
        assert_sorted(result, lambda item: (-item[0], item[1]), "IC10")
        direct = set(graph.knows[int(row[0])])
        for item in result:
            require(item[1] not in direct, "IC10 excludes direct friends")
        cases += 1

    _header, rows = params("interactive_11_param.txt")
    for row in rows:
        result = ic11(graph, int(row[0]), row[1], int(row[2]))
        require(len(result) <= 10, "IC11 limit")
        ordered = sorted(result, key=lambda item: item[2], reverse=True)
        ordered = sorted(ordered, key=lambda item: (item[0], item[1]))
        require(result == ordered, "IC11 order")
        for item in result:
            require(item[0] < int(row[2]), "IC11 year")
        cases += 1

    _header, rows = params("interactive_12_param.txt")
    for row in rows:
        result = ic12(graph, int(row[0]), row[1])
        require(len(result) <= 20, "IC12 limit")
        assert_sorted(result, lambda item: (-item[0], item[1]), "IC12")
        cases += 1

    _header, rows = params("interactive_13_param.txt")
    for row in rows:
        left, right = int(row[0]), int(row[1])
        result = ic13(graph, left, right)
        if left not in graph.person or right not in graph.person:
            require(result == [], "IC13 missing person")
        else:
            require(len(result) == 1, "IC13 one length")
            again = shortest_knows(graph, left, right)
            expected = -1 if again is None else len(again) - 1
            require(result[0] == expected, "IC13 length")
        cases += 1

    weights = build_reply_weights(graph)
    _header, rows = params("interactive_14_param.txt")
    for row in rows:
        result = ic14(graph, int(row[0]), int(row[1]), weights)
        require(all(result[i][0] >= result[i + 1][0] for i in range(len(result) - 1)), "IC14 order")
        distance = ic13(graph, int(row[0]), int(row[1]))
        if distance == [-1] or distance == []:
            require(result == [], "IC14 no path")
        else:
            require(result, "IC14 has a shortest path")
            require(all(len(path) - 1 == distance[0] for _weight, path in result), "IC14 length")
        cases += 1

    for person_id in graph.person:
        require(len(is1(graph, person_id)) == 1, "IS1")
        is2_rows = is2(graph, person_id)
        require(len(is2_rows) <= 10, "IS2 limit")
        assert_sorted(is2_rows, lambda item: (-item[2], item[0]), "IS2")
        is3_rows = is3(graph, person_id)
        assert_sorted(is3_rows, lambda item: (-item[0], item[1]), "IS3")
        cases += 3
    for message_id in graph.message:
        require(len(is4(graph, message_id)) == 1, "IS4")
        require(len(is5(graph, message_id)) == 1, "IS5")
        is6(graph, message_id)
        is7_rows = is7(graph, message_id)
        assert_sorted(is7_rows, lambda item: (-item[0], item[1]), "IS7")
        cases += 4
    return cases


def apply_updates(graph, root):
    events = []
    for name in ("updateStream_0_0_person.csv", "updateStream_0_0_forum.csv"):
        for row in pipe_rows(os.path.join(root, "update_streams", name)):
            events.append((int(row[0]), int(row[2]), row[3:]))
    events.sort(key=lambda item: item[0])
    for _when, op, fields in events:
        if op == 1:
            person_id = int(fields[0])
            require(int(fields[8]) in graph.place, "INS1 city")
            graph.add_vertex(person_id)
            graph.person[person_id] = {
                "first": fields[1], "last": fields[2], "gender": fields[3], "birthday": int(fields[4]),
                "creation": int(fields[5]), "ip": fields[6], "browser": fields[7],
                "langs": split_list(fields[9]), "emails": split_list(fields[10]),
                "city": int(fields[8]), "interests": set(), "study": [], "work": [],
            }
            for tag_id in split_list(fields[11]):
                require(int(tag_id) in graph.tag, "INS1 tag")
                graph.person[person_id]["interests"].add(int(tag_id))
                graph.add_edge(person_id)
            for org_id, year in split_pairs(fields[12]):
                require(org_id in graph.org, "INS1 university")
                graph.person[person_id]["study"].append((org_id, year))
                graph.add_edge(person_id)
            for org_id, year in split_pairs(fields[13]):
                require(org_id in graph.org, "INS1 company")
                graph.person[person_id]["work"].append((org_id, year))
                graph.add_edge(person_id)
        elif op in (2, 3):
            person_id, message_id, created = int(fields[0]), int(fields[1]), int(fields[2])
            require(person_id in graph.person, "like person")
            require(message_id in graph.message, "like message")
            graph.likes[(person_id, message_id)] = created
            graph.add_edge(person_id)
        elif op == 4:
            forum_id = int(fields[0])
            graph.add_vertex(forum_id)
            graph.forum[forum_id] = {
                "title": fields[1], "creation": int(fields[2]), "moderator": int(fields[3]),
                "tags": set(), "members": {},
            }
            require(int(fields[3]) in graph.person, "INS4 moderator")
            graph.add_edge(forum_id)
            for tag_id in split_list(fields[4]):
                require(int(tag_id) in graph.tag, "INS4 tag")
                graph.forum[forum_id]["tags"].add(int(tag_id))
                graph.add_edge(forum_id)
        elif op == 5:
            forum_id, person_id, joined = int(fields[0]), int(fields[1]), int(fields[2])
            require(forum_id in graph.forum and person_id in graph.person, "INS5")
            graph.forum[forum_id]["members"][person_id] = joined
            graph.add_edge(forum_id)
        elif op == 6:
            post_id = int(fields[0])
            author, forum_id, country = int(fields[8]), int(fields[9]), int(fields[10])
            require(author in graph.person and forum_id in graph.forum and country in graph.place, "INS6")
            graph.add_vertex(post_id)
            graph.message[post_id] = {
                "kind": "post", "image": optional_text(fields[1]), "creation": int(fields[2]),
                "content": optional_text(fields[6]), "creator": author, "place": country,
                "forum": forum_id, "tags": set(), "reply_to": None,
            }
            graph.creator_messages[author].append(post_id)
            graph.add_edge(author)
            for tag_id in split_list(fields[11]):
                require(int(tag_id) in graph.tag, "INS6 tag")
                graph.message[post_id]["tags"].add(int(tag_id))
                graph.add_edge(post_id)
        elif op == 7:
            comment_id = int(fields[0])
            author, country = int(fields[6]), int(fields[7])
            reply_post, reply_comment = int(fields[8]), int(fields[9])
            parent = reply_post if reply_post != -1 else reply_comment
            require(author in graph.person and country in graph.place, "INS7 endpoint")
            require(parent in graph.message, "INS7 parent")
            graph.add_vertex(comment_id)
            graph.message[comment_id] = {
                "kind": "comment", "image": None, "creation": int(fields[1]),
                "content": optional_text(fields[4]), "creator": author, "place": country,
                "forum": None, "tags": set(), "reply_to": parent,
            }
            graph.creator_messages[author].append(comment_id)
            graph.post_replies[parent].append(comment_id)
            graph.add_edge(author)
            for tag_id in split_list(fields[10]):
                require(int(tag_id) in graph.tag, "INS7 tag")
                graph.message[comment_id]["tags"].add(int(tag_id))
                graph.add_edge(comment_id)
        elif op == 8:
            left, right, created = int(fields[0]), int(fields[1]), int(fields[2])
            require(left in graph.person and right in graph.person, "INS8")
            graph.knows_link(left, right, created)
        else:
            raise AssertionError("unknown update %s" % op)
    return len(events)


def cross_check_with_sql(graph, root):
    import duckdb
    con = duckdb.connect()
    con.execute("CREATE TABLE person (id BIGINT, first VARCHAR, last VARCHAR)")
    con.execute("CREATE TABLE knows (src BIGINT, dst BIGINT)")
    con.execute("CREATE TABLE message (id BIGINT, creator BIGINT, creation BIGINT, kind VARCHAR, reply_to BIGINT)")
    con.executemany("INSERT INTO person VALUES (?, ?, ?)",
                    [(pid, person["first"], person["last"]) for pid, person in graph.person.items()])
    knows_rows = []
    for src, dests in graph.knows.items():
        for dst in dests:
            knows_rows.append((src, dst))
    con.executemany("INSERT INTO knows VALUES (?, ?)", knows_rows)
    con.executemany("INSERT INTO message VALUES (?, ?, ?, ?, ?)",
                    [(mid, message["creator"], message["creation"], message["kind"], message["reply_to"])
                     for mid, message in graph.message.items()])

    for row in list(pipe_rows(os.path.join(root, "substitution_parameters", "interactive_2_param.txt")))[1:]:
        person_id, max_date = int(row[0]), int(row[1])
        sql = con.execute("""
            SELECT k.dst, m.id, m.creation
            FROM knows k JOIN message m ON m.creator = k.dst
            WHERE k.src = ? AND m.creation <= ?
            ORDER BY m.creation DESC, m.id ASC
            LIMIT 20
        """, [person_id, max_date]).fetchall()
        got = [(item[0], item[3], item[5]) for item in ic2(graph, person_id, max_date)]
        require(sql == got, "IC2 SQL mismatch %s" % person_id)

    for row in list(pipe_rows(os.path.join(root, "substitution_parameters", "interactive_9_param.txt")))[1:]:
        person_id, max_date = int(row[0]), int(row[1])
        sql = con.execute("""
            WITH RECURSIVE hop(id, dist) AS (
                SELECT dst, 1 FROM knows WHERE src = ?
                UNION
                SELECT k.dst, hop.dist + 1 FROM hop JOIN knows k ON k.src = hop.id
                WHERE hop.dist < 2 AND k.dst <> ?
            )
            SELECT DISTINCT m.creator, m.id, m.creation
            FROM hop JOIN message m ON m.creator = hop.id
            WHERE m.creation < ?
            ORDER BY m.creation DESC, m.id ASC
            LIMIT 20
        """, [person_id, person_id, max_date]).fetchall()
        got = [(item[0], item[3], item[5]) for item in ic9(graph, person_id, max_date)]
        require(list(sql) == got, "IC9 SQL mismatch %s" % person_id)

    for row in list(pipe_rows(os.path.join(root, "substitution_parameters", "interactive_1_param.txt")))[1:]:
        person_id, first = int(row[0]), row[1]
        sql = con.execute("""
            WITH hop AS (
                SELECT dst AS id, 1 AS dist FROM knows WHERE src = ?
                UNION ALL
                SELECT b.dst, 2 FROM knows a JOIN knows b ON b.src = a.dst
                WHERE a.src = ? AND b.dst <> ?
                UNION ALL
                SELECT c.dst, 3 FROM knows a
                JOIN knows b ON b.src = a.dst
                JOIN knows c ON c.src = b.dst
                WHERE a.src = ? AND c.dst <> ?
            )
            SELECT p.id, MIN(h.dist) AS dist
            FROM hop h JOIN person p ON p.id = h.id
            WHERE p.first = ?
            GROUP BY p.id, p.last
            ORDER BY dist, p.last, p.id
            LIMIT 20
        """, [person_id, person_id, person_id, person_id, person_id, first]).fetchall()
        got = [(item[2], item[0]) for item in ic1(graph, person_id, first)]
        require(list(sql) == got, "IC1 SQL mismatch %s %s" % (person_id, list(sql)[:3]))

    for row in list(pipe_rows(os.path.join(root, "substitution_parameters", "interactive_8_param.txt")))[1:]:
        person_id = int(row[0])
        sql = con.execute("""
            SELECT c.creation, c.id, c.creator
            FROM message parent
            JOIN message c ON c.reply_to = parent.id
            WHERE parent.creator = ? AND c.kind = 'comment'
            ORDER BY c.creation DESC, c.id ASC
            LIMIT 20
        """, [person_id]).fetchall()
        got = [(item[0], item[1], item[2]) for item in ic8(graph, person_id)]
        require(list(sql) == got, "IC8 SQL mismatch %s" % person_id)

    for person_id in list(graph.person)[:30]:
        sql = con.execute("SELECT id, first, last FROM person WHERE id = ?", [person_id]).fetchone()
        got = is1(graph, person_id)[0]
        require(sql == (person_id, got[0], got[1]), "IS1 SQL mismatch")


def main():
    root = sys.argv[1]
    library = sys.argv[2]
    ids = GraphIds(library)
    graph = load_graph(root, ids)
    require(ids.vertex_count == len(graph.vids), "vertex id count")
    cases = check_reads(graph, root)
    cross_check_with_sql(graph, root)
    updates = apply_updates(graph, root)
    cases_after = check_reads(graph, root)
    print("people=%d messages=%d knows_pairs=%d vertices=%d edges=%d" % (
        len(graph.person), len(graph.message), sum(len(v) for v in graph.knows.values()) // 2,
        ids.vertex_count, ids.edge_count))
    print("interactive cases before updates=%d after updates=%d updates=%d" % (cases, cases_after, updates))
    print("ldbc snb interactive cases passed")


if __name__ == "__main__":
    main()
