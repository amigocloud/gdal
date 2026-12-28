#!/usr/bin/env pytest
# -*- coding: utf-8 -*-
###############################################################################
#
# Project:  GDAL/OGR Test Suite
# Purpose:  AmigoCloud driver testing.
# Author:   Ragi Yaser Burhum
#
###############################################################################
# Copyright (c) 2026, Ragi Yaser Burhum
#
# SPDX-License-Identifier: MIT
###############################################################################

import json
import re
import sqlite3
import struct
import threading
import time
import uuid
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

import gdaltest
import pytest

from osgeo import gdal, ogr, osr

pytestmark = pytest.mark.require_driver("AmigoCloud")

TOKEN = "secret_token"
COLUMN_TYPES = (
    "string integer bigint float boolean date time datetime geometry json"
).split()
WKB_TYPES = {
    1: "POINT",
    2: "LINESTRING",
    3: "POLYGON",
    4: "MULTIPOINT",
    5: "MULTILINESTRING",
    6: "MULTIPOLYGON",
    7: "GEOMETRYCOLLECTION",
}


###############################################################################
# Minimal AmigoCloud server. SQL statements are run by SQLite, so the tests can
# check what is really stored.


def split_ewkb(ewkb):
    """Return the SRID, the type name and the geometry of an hexadecimal EWKB"""
    data = bytes.fromhex(ewkb)
    wkb_type, srid = struct.unpack("<II", data[1:9])
    assert wkb_type & 0x20000000, "no SRID in EWKB"
    wkb_type &= ~0x20000000
    has_z = wkb_type & 0x80000000 or 1000 <= wkb_type & 0xFFFF < 2000
    name = WKB_TYPES[(wkb_type & 0xFFFF) % 1000] + ("Z" if has_z else "")
    geom = ogr.CreateGeometryFromWkb(data[:1] + struct.pack("<I", wkb_type) + data[9:])
    return srid, name, geom


def ewkb(wkt, srid=4326):
    wkb = ogr.CreateGeometryFromWkt(wkt).ExportToWkb(ogr.wkbNDR)
    wkb_type = struct.unpack("<I", wkb[1:5])[0] | 0x20000000
    return (wkb[:1] + struct.pack("<II", wkb_type, srid) + wkb[5:]).hex().upper()


def sql_intersects_box(ewkb, minx, miny, maxx, maxy):
    if ewkb is None:
        return False
    env = split_ewkb(ewkb)[2].GetEnvelope()
    return env[0] <= maxx and env[1] >= minx and env[2] <= maxy and env[3] >= miny


def sql_intersects(ewkb, filter_ewkb):
    """Like PostGIS, fails with collections and some invalid geometries"""
    srid, name, geom = split_ewkb(ewkb)
    filter_srid, filter_name, filter_geom = split_ewkb(filter_ewkb)
    assert srid == filter_srid
    assert "GEOMETRYCOLLECTION" not in (name, filter_name)
    assert geom.IsValid() and filter_geom.IsValid()
    return geom.Intersects(filter_geom)


class SQLExtent:
    def __init__(self):
        self.geoms = ogr.Geometry(ogr.wkbGeometryCollection)

    def step(self, ewkb):
        if ewkb is not None:
            self.geoms.AddGeometry(split_ewkb(ewkb)[2])

    def finalize(self):
        if self.geoms.IsEmpty():
            return None
        env = self.geoms.GetEnvelope()
        return f"BOX({env[0]} {env[2]},{env[1]} {env[3]})"


class Refused(Exception):
    """Request refused by the server: HTTP status and JSON reply"""


class FakeAmigoCloud(ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self):
        super().__init__(("127.0.0.1", 0), FakeAmigoCloudHandler)
        self.url = f"http://127.0.0.1:{self.server_port}/api/v1"
        self.lock = threading.Lock()
        self.requests = []  # (method, path, query parameters, body)
        self.connections = 0
        self.replies = []  # replies forced by a test, see reply_once()
        self.datasets = {}  # id -> {"name": ..., "schema": [...]}
        self.jobs = {}
        self.failed_changesets = []
        self.jobs_allowed = True  # False with a project token
        self.jobs_pending = False  # True if jobs never finish
        self.max_page_size = 1000
        self.db = sqlite3.connect(
            ":memory:", check_same_thread=False, isolation_level=None
        )
        self.db.create_function("current_schema", 0, lambda: "public")
        self.db.create_function("Find_SRID", 3, lambda *args: 4326)
        self.db.create_function("ST_SRID", 1, lambda g: g and split_ewkb(g)[0])
        self.db.create_function("intersects_box", 5, sql_intersects_box)
        self.db.create_function("ST_Intersects", 2, sql_intersects)
        self.db.create_aggregate("ST_Extent", 1, SQLExtent)
        self.db.execute("CREATE TABLE spatial_ref_sys(srid, srtext)")
        for code in (4326, 32633):
            srs = osr.SpatialReference()
            srs.ImportFromEPSG(code)
            self.db.execute(
                "INSERT INTO spatial_ref_sys VALUES (?, ?)", (code, srs.ExportToWkt())
            )

    # Functions used by the tests

    def add_dataset(self, *columns, name="test", rows=()):
        """Columns are "name:type" or "name:geometry:geometry_type". Return the ID"""
        schema = []
        for column in columns:
            column = column.split(":")
            schema.append({"name": column[0], "type": column[1], "nullable": True})
            if column[1] == "geometry":
                schema[-1]["geometry_type"] = column[2]
        dataset_id = self.create(name, schema)
        for row in rows:
            self.insert(dataset_id, uuid.uuid4().hex, row)
        return dataset_id

    def rows(self, dataset_id):
        """Stored rows, in insertion order"""
        cur = self.db.execute(f"SELECT * FROM dataset_{dataset_id} ORDER BY rowid")
        return [dict(zip([c[0] for c in cur.description], row)) for row in cur]

    def reply_once(self, method, path, status, body):
        """Force the reply to the next request to a path that ends with path"""
        self.replies.append((method, path, status, body))

    def sent(self, method, path=""):
        """Requests received for a path that ends with path"""
        return [r for r in self.requests if r[0] == method and r[1].endswith(path)]

    # Implementation of the API

    def create(self, name, schema):
        for column in schema:
            if not re.fullmatch(r"\w{1,63}", column["name"]):
                raise Refused(
                    400, {"schema": [f"'{column['name']}' is not a valid column name"]}
                )
            if column["type"] not in COLUMN_TYPES:
                raise Refused(
                    400, {"schema": [f"'{column['type']}' is not a valid column type"]}
                )
            column["name"] = column["name"].lower()
        dataset_id = 1001 + len(self.datasets)
        schema = schema + [{"name": "amigo_id", "type": "string", "nullable": False}]
        self.datasets[dataset_id] = {"name": name, "schema": schema}
        columns = ", ".join(f'"{column["name"]}"' for column in schema)
        self.db.execute(f"CREATE TABLE dataset_{dataset_id} ({columns})")
        return dataset_id

    def insert(self, dataset_id, amigo_id, new):
        """Insert a row, or update it if amigo_id exists"""
        row = {"amigo_id": amigo_id}
        if not re.fullmatch("[0-9a-f]{32}", amigo_id):
            raise ValueError(f"invalid amigo_id {amigo_id}")
        for column in self.datasets[dataset_id]["schema"]:
            name, value = column["name"], new.get(column["name"])
            if name == "amigo_id" or name not in new:
                continue
            if value is not None:
                if column["type"] == "boolean" and not isinstance(value, bool):
                    raise ValueError(
                        f'column "{name}" is of type boolean but expression is of '
                        f"type {type(value).__name__}"
                    )
                if column["type"] == "geometry":
                    srid, geom_type, _ = split_ewkb(value)
                    if srid != 4326:
                        raise ValueError(f"Geometry SRID ({srid}) does not match")
                    if column["geometry_type"] not in ("GEOMETRY", geom_type):
                        raise ValueError(f"Geometry type ({geom_type}) does not match")
            row[name] = value
        for column in self.datasets[dataset_id]["schema"]:
            if not column["nullable"] and row.get(column["name"]) is None:
                raise ValueError(f'null value in column "{column["name"]}"')
        table = f"dataset_{dataset_id}"
        assignments = ", ".join(f'"{name}" = ?' for name in row)
        if not self.db.execute(
            f"UPDATE {table} SET {assignments} WHERE amigo_id = ?",
            (*row.values(), amigo_id),
        ).rowcount:
            names = ", ".join(f'"{name}"' for name in row)
            self.db.execute(
                f"INSERT INTO {table} ({names}) VALUES ({', '.join('?' * len(row))})",
                tuple(row.values()),
            )

    def run_sql(self, sql):
        sql = re.sub(
            r"(\"[^\"]+\") && 'BOX3D\((\S+) (\S+), (\S+) (\S+)\)'::box3d",
            r"intersects_box(\1, \2, \3, \4, \5)",
            sql,
        ).replace("::geometry", "")
        try:
            return self.db.execute(sql)
        except sqlite3.Error as e:
            raise Refused(400, {"query": sql, "error": str(e)})

    def select(self, params):
        sql = params.get("query", "")
        without_comments = re.sub(r"--.*|/\*.*?\*/", "", sql)
        if not re.match(r"\s*\(*\s*(SELECT|WITH)\b", without_comments, re.I):
            error = "The SQL API does not support this type of queries yet"
            raise Refused(400, {"query": sql, "error": error})
        cur = self.run_sql(sql)
        rows = cur.fetchall()
        limit = int(params.get("limit", 100))
        if limit > 1000:
            limit = 100
        limit = min(limit, self.max_page_size)
        offset = int(params.get("offset", 0))
        types = {}
        for dataset_id in re.findall(r"dataset_(\d+)", sql):
            for column in self.datasets[int(dataset_id)]["schema"]:
                types[column["name"]] = column["type"]
        columns = []
        for i, description in enumerate(cur.description):
            name = description[0]
            if "(" in name:
                name = name[: name.index("(")].lower()
            value = next((row[i] for row in rows if row[i] is not None), None)
            guess = {int: "integer", float: "float"}.get(type(value), "string")
            columns.append({"name": name, "type": types.get(name, guess)})
        data = []
        for row in rows[offset : offset + limit]:
            data.append({})
            for column, value in zip(columns, row):
                if column["type"] == "boolean" and value is not None:
                    value = value in (1, "t", "true")
                elif column["type"] == "json" and value is not None:
                    value = json.loads(value)
                data[-1][column["name"]] = value
        return {
            "query": sql,
            "count": len(rows),
            "next": self.url if offset + limit < len(rows) else None,
            "columns": columns,
            "data": data,
        }

    def write(self, sql):
        action = sql.split()[0].upper()
        if action not in ("INSERT", "UPDATE", "DELETE"):
            error = f"Use GET for '{action}' queries"
            raise Refused(400, {"query": sql, "error": error})
        return {"query": sql, "count": self.run_sql(sql).rowcount}

    def submit(self, changeset):
        """Changes run in a job, so errors are not part of the reply"""
        job = str(uuid.uuid4())
        self.jobs[job] = "SUCCESS"
        if self.jobs_pending:
            return {"job": job}
        self.db.execute("BEGIN")
        try:
            for change in changeset:
                dataset_id = int(change["entity"][len("dataset_") :])
                if change["action"] == "INSERT":
                    for row in change["data"]:
                        amigo_id = row["amigo_id"] or uuid.uuid4().hex
                        self.insert(dataset_id, amigo_id, row["new"])
                elif change["action"] == "TRUNCATE":
                    self.db.execute(f"DELETE FROM dataset_{dataset_id}")
                elif change["action"] == "ADD COLUMN":
                    for column in change["data"]:
                        if not column["new"]["nullable"]:
                            raise ValueError("column contains null values")
                        self.datasets[dataset_id]["schema"].append(column["new"])
                        self.db.execute(
                            f"ALTER TABLE dataset_{dataset_id} "
                            f"ADD COLUMN \"{column['new']['name']}\""
                        )
            self.db.execute("COMMIT")
        except ValueError as e:
            self.db.execute("ROLLBACK")
            self.jobs[job] = "FAILURE"
            self.failed_changesets.insert(
                0,
                {
                    "id": len(self.failed_changesets) + 1,
                    "changeset": changeset,
                    "error": f"\n    DataError:\n    {e}\n    ",
                },
            )
        return {"job": job}

    def process(self, method, path, params, body):
        for i, (reply_method, reply_path, status, reply) in enumerate(self.replies):
            if reply_method == method and path.endswith(reply_path):
                del self.replies[i]
                return status, reply
        if params.get("token") != TOKEN:
            raise Refused(401, {"detail": "Invalid token"})
        body = json.loads(body) if body else None

        if m := re.fullmatch("/me/jobs/(.+)", path):
            if not self.jobs_allowed:
                raise Refused(401, {"error_code": "project_token_limit"})
            status = "PENDING" if self.jobs_pending else self.jobs[m.group(1)]
            return 200, {"status": status}
        path = re.sub("^/users/0", "", path)
        if not path.startswith("/projects/1234/"):
            raise Refused(404, {"detail": "Not found."})
        path = path[len("/projects/1234/") :].rstrip("/")
        if (method, path) == ("GET", "sql"):
            return 200, self.select(params)
        if (method, path) == ("POST", "sql"):
            return 200, self.write(body["query"])
        if (method, path) == ("POST", "submit_changeset"):
            return 200, self.submit(json.loads(body["changeset"]))
        if (method, path) == ("GET", "failed_changesets"):
            return 200, {"results": self.failed_changesets}
        if (method, path) == ("POST", "datasets/create"):
            dataset_id = self.create(body["name"], json.loads(body["schema"]))
            return 200, {"id": dataset_id, "name": body["name"]}
        if (method, path) == ("GET", "datasets"):
            limit = int(params.get("limit", 20))
            offset = int(params.get("offset", 0))
            results = [{"id": k, "name": v["name"]} for k, v in self.datasets.items()]
            return 200, {
                "count": len(results),
                "next": self.url if offset + limit < len(results) else None,
                "results": results[offset : offset + limit],
            }
        m = re.fullmatch(r"datasets/(\d+)(/schema|/submit_change)?", path)
        if m and int(m.group(1)) in self.datasets:
            dataset_id = int(m.group(1))
            dataset = self.datasets[dataset_id]
            if m.group(2) == "/submit_change":
                return 200, self.submit([json.loads(body["change"])])
            if m.group(2) == "/schema":
                return 200, {"schema": dataset["schema"]}
            if method == "DELETE":
                del self.datasets[dataset_id]
                return 204, None
            return 200, {"id": dataset_id, "name": dataset["name"]}
        raise Refused(404, {"detail": "Not found."})


class FakeAmigoCloudHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    disable_nagle_algorithm = True

    def setup(self):
        super().setup()
        self.server.connections += 1

    def log_message(self, *args):
        pass

    def handle_request(self):
        url = urlparse(self.path)
        params = {k: v[0] for k, v in parse_qs(url.query).items()}
        body = self.rfile.read(int(self.headers.get("Content-Length", 0))).decode()
        path = url.path[len("/api/v1") :]
        with self.server.lock:
            self.server.requests.append((self.command, path, params, body))
            try:
                if len(self.path) > 4000:
                    raise Refused(400, "Request Line is too large")
                status, reply = self.server.process(self.command, path, params, body)
            except Refused as e:
                status, reply = e.args
            except json.JSONDecodeError:
                status, reply = 400, {"detail": "JSON parse error"}
        content_type = "application/json"
        if isinstance(reply, str):
            content_type = "text/html" if reply.startswith("<") else "text/plain"
            reply = reply.encode()
        else:
            reply = b"" if reply is None else json.dumps(reply).encode()
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(reply)))
        self.end_headers()
        self.wfile.write(reply)

    do_GET = do_POST = do_DELETE = handle_request


@pytest.fixture()
def server():
    server = FakeAmigoCloud()
    thread = threading.Thread(target=server.serve_forever, args=(0.01,), daemon=True)
    thread.start()
    with gdal.config_options(
        {"AMIGOCLOUD_API_URL": server.url, "AMIGOCLOUD_API_KEY": TOKEN}
    ):
        yield server
    server.shutdown()
    server.server_close()


def open_dataset(*ids, update=False, **kwargs):
    ids = ",".join(str(i) for i in ids)
    return gdal.OpenEx(
        f"AMIGOCLOUD:1234 datasets={ids}",
        gdal.OF_VECTOR | (gdal.OF_UPDATE if update else 0),
        **kwargs,
    )


###############################################################################
# Opening


def test_ogr_amigocloud_open(server):

    dataset_id = server.add_dataset("geom:geometry:POINT", "name:string", "n:integer")
    ds = open_dataset(dataset_id)
    assert ds.GetDriver().GetDescription() == "AmigoCloud"
    assert ds.GetLayerCount() == 1
    lyr = ds.GetLayer(0)
    assert lyr.GetName() == str(dataset_id)
    assert lyr.GetFeatureCount() == 0
    assert lyr.GetGeometryColumn() == "geom"
    assert lyr.GetSpatialRef().GetAuthorityCode(None) == "4326"
    lyr_defn = lyr.GetLayerDefn()
    assert lyr_defn.GetFieldDefn(lyr_defn.GetFieldIndex("name")).GetType() == (
        ogr.OFTString
    )
    assert lyr_defn.GetFieldDefn(lyr_defn.GetFieldIndex("n")).GetType() == (
        ogr.OFTInteger
    )


def test_ogr_amigocloud_open_errors(server):

    with pytest.raises(Exception, match="Missing project id"):
        ogr.Open("AMIGOCLOUD:")

    with gdal.config_option("AMIGOCLOUD_API_KEY", None):
        with pytest.raises(Exception, match="AMIGOCLOUD_API_KEY is not defined"):
            ogr.Open("AMIGOCLOUD:1234")

    with gdal.config_option("AMIGOCLOUD_API_KEY", "wrong"):
        with pytest.raises(Exception):
            ogr.Open("AMIGOCLOUD:1234")


###############################################################################
# Reading


def test_ogr_amigocloud_read(server):

    rows = [
        {"geom": ewkb(f"POINT ({i} {i})"), "n": i, "big": 1 << 40, "x": 0.5, "b": True}
        for i in range(250)
    ]
    dataset_id = server.add_dataset(
        "geom:geometry:POINT",
        "n:integer",
        "big:bigint",
        "x:float",
        "b:boolean",
        rows=rows,
    )
    ds = open_dataset(dataset_id)
    lyr = ds.GetLayer(0)
    assert lyr.GetFeatureCount() == 250
    assert sorted(f["n"] for f in lyr) == list(range(250))
    assert lyr.GetExtent() == (0, 249, 0, 249)

    lyr.SetAttributeFilter("n = 3")
    assert lyr.GetFeatureCount() == 1
    f = lyr.GetNextFeature()
    assert f["n"] == 3
    assert f["big"] == 1 << 40
    assert f["x"] == 0.5
    assert f["b"] == 1
    assert f.GetGeometryRef().ExportToWkt() == "POINT (3 3)"
    assert lyr.GetNextFeature() is None
    assert lyr.GetFeature(f.GetFID())["n"] == 3

    lyr.SetAttributeFilter(None)
    lyr.SetSpatialFilterRect(9.5, 9.5, 12.5, 12.5)
    assert lyr.GetFeatureCount() == 3
    assert sorted(f["n"] for f in lyr) == [10, 11, 12]


def test_ogr_amigocloud_execute_sql(server):

    dataset_id = server.add_dataset("n:integer", rows=[{"n": 1}, {"n": 2}])
    ds = open_dataset(dataset_id)
    with ds.ExecuteSQL(f"SELECT sum(n) AS total FROM dataset_{dataset_id}") as lyr:
        assert lyr.GetNextFeature()["total"] == 3

    with pytest.raises(Exception, match="no such table"):
        ds.ExecuteSQL("SELECT * FROM missing")


###############################################################################
# Writing


def test_ogr_amigocloud_create_layer(server):

    srs = osr.SpatialReference()
    srs.ImportFromEPSG(4326)
    with gdal.OpenEx("AMIGOCLOUD:1234", gdal.OF_VECTOR | gdal.OF_UPDATE) as ds:
        lyr = ds.CreateLayer("new layer", srs, ogr.wkbPoint)
        lyr.CreateField(ogr.FieldDefn("name", ogr.OFTString))
        lyr.CreateField(ogr.FieldDefn("n", ogr.OFTInteger))
        f = ogr.Feature(lyr.GetLayerDefn())
        f["name"] = "first"
        f["n"] = 1
        f.SetGeometry(ogr.CreateGeometryFromWkt("POINT (1 2)"))
        lyr.CreateFeature(f)

    ((dataset_id, dataset),) = server.datasets.items()
    assert dataset["name"] == "new layer"
    assert [(c["name"], c["type"]) for c in dataset["schema"]] == [
        ("wkb_geometry", "geometry"),
        ("name", "string"),
        ("n", "integer"),
        ("amigo_id", "string"),
    ]
    (row,) = server.rows(dataset_id)
    assert row["name"] == "first"
    assert row["n"] == 1
    assert row["wkb_geometry"] == ewkb("POINT (1 2)")


def test_ogr_amigocloud_delete(server):

    dataset_id = server.add_dataset("n:integer", rows=[{"n": 1}, {"n": 2}])
    with open_dataset(dataset_id, update=True) as ds:
        lyr = ds.GetLayer(0)
        lyr.SetAttributeFilter("n = 1")
        f = lyr.GetNextFeature()
        lyr.DeleteFeature(f.GetFID())
        assert [row["n"] for row in server.rows(dataset_id)] == [2]
        ds.DeleteLayer(0)
    assert not server.datasets


def test_ogr_amigocloud_read_only(server):

    dataset_id = server.add_dataset("n:integer", rows=[{"n": 1}])
    ds = open_dataset(dataset_id)
    lyr = ds.GetLayer(0)
    f = lyr.GetNextFeature()
    with pytest.raises(Exception, match="read-only"):
        lyr.CreateFeature(f)
    with pytest.raises(Exception, match="read-only"):
        lyr.SetFeature(f)
    with pytest.raises(Exception, match="read-only"):
        lyr.DeleteFeature(f.GetFID())
    with pytest.raises(Exception, match="read-only"):
        lyr.CreateField(ogr.FieldDefn("new"))
    with pytest.raises(Exception, match="read-only"):
        ds.CreateLayer("new")
    with pytest.raises(Exception, match="read-only"):
        ds.DeleteLayer(0)


@pytest.mark.parametrize("value", ["caf\u00e9", "\u65e5\u672c", "\U0001f600"])
def test_ogr_amigocloud_non_ascii(server, value):

    dataset_id = server.add_dataset("name:string", "poblaci\u00f3n:string")
    with open_dataset(dataset_id, update=True) as ds:
        lyr = ds.GetLayer(0)
        f = ogr.Feature(lyr.GetLayerDefn())
        f["name"] = value
        f["poblaci\u00f3n"] = value
        lyr.CreateFeature(f)
    (row,) = server.rows(dataset_id)
    assert row["name"] == value
    assert row["poblaci\u00f3n"] == value

    with open_dataset(dataset_id, update=True) as ds:
        ds.ExecuteSQL(f"UPDATE dataset_{dataset_id} SET name = '{value}2'")
    (row,) = server.rows(dataset_id)
    assert row["name"] == value + "2"


@pytest.mark.parametrize(
    "value",
    ["Children's park", 'say "hi"', "C:\\temp\\new", "a\tb\r\nc", "\\u00e9", "'"],
)
def test_ogr_amigocloud_update_special_characters(server, value):

    dataset_id = server.add_dataset(
        "name:string", "n:integer", rows=[{"name": value, "n": 1}]
    )
    with gdaltest.disable_exceptions():
        for i in range(2):
            ds = open_dataset(dataset_id, update=True)
            lyr = ds.GetLayer(0)
            f = lyr.GetNextFeature()
            assert f["name"] == value
            f["n"] = 10 + i
            lyr.SetFeature(f)
            (row,) = server.rows(dataset_id)
            assert row["name"] == value
            assert row["n"] == 10 + i


def test_ogr_amigocloud_update_does_not_set_amigo_id(server):

    dataset_id = server.add_dataset("n:integer", rows=[{"n": 1}])
    ds = open_dataset(dataset_id, update=True)
    lyr = ds.GetLayer(0)
    f = lyr.GetNextFeature()
    f["n"] = 2
    with gdaltest.disable_exceptions():
        lyr.SetFeature(f)
    (request,) = server.sent("POST", "/sql")
    sql = json.loads(request[3])["query"]
    assert "n" in sql
    assert "amigo_id" not in sql[: sql.index("WHERE")]


def test_ogr_amigocloud_update_return_code(server):

    dataset_id = server.add_dataset("n:integer", rows=[{"n": 1}])
    ds = open_dataset(dataset_id, update=True)
    lyr = ds.GetLayer(0)
    f = lyr.GetNextFeature()
    f["n"] = 2
    assert lyr.SetFeature(f) == ogr.OGRERR_NONE
    assert server.rows(dataset_id)[0]["n"] == 2

    server.db.execute(f"DELETE FROM dataset_{dataset_id}")
    with pytest.raises(Exception, match="Non existing feature"):
        lyr.SetFeature(f)


def test_ogr_amigocloud_delete_missing_feature(server):

    dataset_id = server.add_dataset("n:integer", rows=[{"n": 1}])
    ds = open_dataset(dataset_id, update=True)
    lyr = ds.GetLayer(0)
    fid = lyr.GetNextFeature().GetFID()
    assert lyr.DeleteFeature(fid) == ogr.OGRERR_NONE
    assert not server.rows(dataset_id)
    with gdaltest.disable_exceptions():
        assert lyr.DeleteFeature(fid) == ogr.OGRERR_NON_EXISTING_FEATURE


@pytest.mark.parametrize("status", [200, 403])
def test_ogr_amigocloud_refused_by_server(server, status):

    dataset_id = server.add_dataset("n:integer", rows=[{"n": 1}])
    ds = open_dataset(dataset_id, update=True)
    lyr = ds.GetLayer(0)
    fid = lyr.GetNextFeature().GetFID()
    refused = {"error": "permission denied"}
    with gdaltest.disable_exceptions(), gdal.quiet_errors():
        server.reply_once("POST", "/sql", status, refused)
        assert lyr.DeleteFeature(fid) == ogr.OGRERR_FAILURE
        assert "permission denied" in gdal.GetLastErrorMsg()

        server.reply_once("POST", "/submit_change", status, refused)
        assert lyr.CreateField(ogr.FieldDefn("new")) == ogr.OGRERR_FAILURE
        assert lyr.GetLayerDefn().GetFieldIndex("new") == -1

        if status != 200:
            server.reply_once("DELETE", f"/datasets/{dataset_id}", status, refused)
            assert ds.DeleteLayer(0) == ogr.OGRERR_FAILURE


def test_ogr_amigocloud_overwrite(server):

    dataset_id = server.add_dataset("n:integer", rows=[{"n": 1}, {"n": 2}])
    options = ["OVERWRITE=YES"]

    with pytest.raises(Exception, match="requires update mode"):
        open_dataset(dataset_id, open_options=options)
    assert len(server.rows(dataset_id)) == 2

    server.reply_once("POST", "/sql", 403, {"error": "permission denied"})
    with pytest.raises(Exception, match="permission denied"):
        open_dataset(dataset_id, update=True, open_options=options)
    assert len(server.rows(dataset_id)) == 2

    with open_dataset(dataset_id, update=True, open_options=options) as ds:
        assert not server.rows(dataset_id)
        f = ogr.Feature(ds.GetLayer(0).GetLayerDefn())
        f["n"] = 3
        ds.GetLayer(0).CreateFeature(f)
    assert [row["n"] for row in server.rows(dataset_id)] == [3]


def test_ogr_amigocloud_sql_method(server):

    dataset_id = server.add_dataset(
        "updated_at:string", rows=[{"updated_at": "insert"}, {"updated_at": "delete"}]
    )
    ds = open_dataset(dataset_id, update=True)
    lyr = ds.GetLayer(0)
    assert sorted(f["updated_at"] for f in lyr) == ["delete", "insert"]
    lyr.SetAttributeFilter("updated_at = 'delete'")
    assert lyr.GetFeatureCount() == 1
    assert not server.sent("POST")

    ds.ExecuteSQL(f"Update dataset_{dataset_id} SET updated_at = 'x'")
    assert [row["updated_at"] for row in server.rows(dataset_id)] == ["x", "x"]


@pytest.mark.parametrize(
    "sql",
    [
        "\n\tSELECT 5 AS n",
        "-- comment\nSELECT 5 AS n",
        "/* comment */ SELECT 5 AS n",
        "SELECT 5 AS n ; \n",
        "WITH t AS (SELECT 5 AS n) SELECT n FROM t",
    ],
)
def test_ogr_amigocloud_sql_prefix_and_suffix(server, sql):

    ds = open_dataset(server.add_dataset("n:integer"))
    with ds.ExecuteSQL(sql) as lyr:
        assert lyr.GetNextFeature()["n"] == 5


@pytest.mark.parametrize("sql", ["", ";", "-- comment", "/* comment"])
def test_ogr_amigocloud_sql_without_statement(server, sql):

    ds = open_dataset(server.add_dataset("n:integer"), update=True)
    with pytest.raises(Exception, match="does not support"):
        ds.ExecuteSQL(sql)


def test_ogr_amigocloud_plus_sign_in_query(server):

    rows = [{"name": "+34 600"}, {"name": "a & b = 100%"}, {"name": "caf\u00e9"}]
    dataset_id = server.add_dataset("name:string", rows=rows)
    ds = open_dataset(dataset_id)
    lyr = ds.GetLayer(0)
    for row in rows:
        lyr.SetAttributeFilter(f"name = '{row['name']}'")
        assert [f["name"] for f in lyr] == [row["name"]]
    with ds.ExecuteSQL("SELECT 1 + 2 AS n") as sql_lyr:
        assert sql_lyr.GetNextFeature()["n"] == 3


def test_ogr_amigocloud_sql_reset_reading(server):

    dataset_id = server.add_dataset("n:integer", rows=[{"n": i} for i in range(3)])
    ds = open_dataset(dataset_id)
    with ds.ExecuteSQL(f"SELECT * FROM dataset_{dataset_id}") as lyr:
        assert lyr.GetFeatureCount() == 3
        assert [f["n"] for f in lyr] == [0, 1, 2]
        assert [f["n"] for f in lyr] == [0, 1, 2]


def test_ogr_amigocloud_many_columns(server):

    names = [f"a_rather_long_column_name_{i}" for i in range(150)]
    dataset_id = server.add_dataset(
        *(f"{name}:integer" for name in names), rows=[{names[149]: 5}]
    )
    ds = open_dataset(dataset_id)
    lyr = ds.GetLayer(0)
    f = lyr.GetNextFeature()
    assert f[names[149]] == 5
    assert lyr.GetFeature(f.GetFID())[names[149]] == 5


def test_ogr_amigocloud_filter_on_second_geometry(server):

    dataset_id = server.add_dataset(
        "a:geometry:POINT",
        "b:geometry:POINT",
        rows=[{"a": ewkb("POINT (0 0)"), "b": ewkb("POINT (50 50)")}],
    )
    ds = open_dataset(dataset_id)
    lyr = ds.GetLayer(0)
    lyr.SetSpatialFilterRect(1, 49, 49, 51, 51)
    assert lyr.GetFeatureCount() == 1
    assert len([f for f in lyr]) == 1


def test_ogr_amigocloud_insert_two_geometries(server):

    dataset_id = server.add_dataset("a:geometry:POINT", "b:geometry:POINT")
    with open_dataset(dataset_id, update=True) as ds:
        f = ogr.Feature(ds.GetLayer(0).GetLayerDefn())
        f.SetGeomField(0, ogr.CreateGeometryFromWkt("POINT (1 2)"))
        f.SetGeomField(1, ogr.CreateGeometryFromWkt("POINT (3 4)"))
        ds.GetLayer(0).CreateFeature(f)
    (row,) = server.rows(dataset_id)
    assert row["a"] == ewkb("POINT (1 2)")
    assert row["b"] == ewkb("POINT (3 4)")


@pytest.mark.parametrize(
    "sql,expected",
    [
        ("SELECT * FROM {} ORDER BY n LIMIT 150", 150),
        ("SELECT * FROM {} ORDER BY n\nLIMIT 5", 5),
        ("SELECT * FROM {} ORDER BY n", 250),
        ("SELECT n FROM {} ORDER BY n", 250),
    ],
)
def test_ogr_amigocloud_sql_paging(server, sql, expected):

    dataset_id = server.add_dataset("n:integer", rows=[{"n": i} for i in range(250)])
    ds = open_dataset(dataset_id)
    with ds.ExecuteSQL(sql.format(f"dataset_{dataset_id}")) as lyr:
        rows = []
        fids = set()
        while len(rows) <= expected and (f := lyr.GetNextFeature()):
            rows.append(f["n"])
            fids.add(f.GetFID())
        assert rows == list(range(expected))
        assert len(fids) == expected


def test_ogr_amigocloud_filter_containing_limit(server):

    rows = [{"name": "speed limit 50"} for i in range(150)]
    dataset_id = server.add_dataset("name:string", rows=rows)
    ds = open_dataset(dataset_id)
    lyr = ds.GetLayer(0)
    lyr.SetAttributeFilter("name = 'speed limit 50'")
    count = 0
    while count <= 150 and lyr.GetNextFeature():
        count += 1
    assert count == 150


@pytest.mark.parametrize("page_size,requests", [(None, 2), ("400", 3), ("5000", 2)])
def test_ogr_amigocloud_page_size(server, page_size, requests):

    rows = [{"n": i} for i in range(1100)]
    dataset_id = server.add_dataset("n:integer", rows=rows)
    with gdal.config_option("AMIGOCLOUD_PAGE_SIZE", page_size):
        ds = open_dataset(dataset_id)
    lyr = ds.GetLayer(0)
    lyr.GetLayerDefn()
    server.requests.clear()
    assert sorted(f["n"] for f in lyr) == list(range(1100))
    assert len(server.requests) == requests


@pytest.mark.parametrize(
    "suffix", ["", " LIMIT 5", " LIMIT 50 OFFSET 0", "\nLIMIT 1 --"]
)
def test_ogr_amigocloud_sql_srs(server, suffix):

    dataset_id = server.add_dataset(
        "geom:geometry:POINT", rows=[{"geom": ewkb("POINT (1 2)")}]
    )
    ds = open_dataset(dataset_id)
    with ds.ExecuteSQL(f"SELECT * FROM dataset_{dataset_id}{suffix}") as lyr:
        assert lyr.GetSpatialRef().GetAuthorityCode(None) == "4326"


def test_ogr_amigocloud_insert_boolean(server):

    dataset_id = server.add_dataset("b:boolean", "n:integer")
    with open_dataset(dataset_id, update=True) as ds:
        for value in (1, 0, None):
            f = ogr.Feature(ds.GetLayer(0).GetLayerDefn())
            f["b"] = value
            f["n"] = 5
            ds.GetLayer(0).CreateFeature(f)
    assert [row["b"] for row in server.rows(dataset_id)] == [True, False, None]
    assert [row["n"] for row in server.rows(dataset_id)] == [5, 5, 5]


@pytest.mark.parametrize(
    "value,expected",
    [
        (0.1, 0.1),
        (0.1 + 0.2, 0.1 + 0.2),
        (1e300, 1e300),
        (float("nan"), "NaN"),
        (float("inf"), "Infinity"),
        (float("-inf"), "-Infinity"),
    ],
)
def test_ogr_amigocloud_write_real(server, value, expected):

    dataset_id = server.add_dataset("x:float", "n:integer")
    with open_dataset(dataset_id, update=True) as ds:
        lyr = ds.GetLayer(0)
        f = ogr.Feature(lyr.GetLayerDefn())
        f["x"] = value
        lyr.CreateFeature(f)
        lyr.SyncToDisk()
        f = lyr.GetNextFeature()
        assert [row["x"] for row in server.rows(dataset_id)] == [expected]
        f["x"] = value
        f["n"] = 1
        lyr.SetFeature(f)
        assert [row["x"] for row in server.rows(dataset_id)] == [expected]


def test_ogr_amigocloud_write_empty_point(server):

    dataset_id = server.add_dataset("geom:geometry:POINT", "n:integer")
    with open_dataset(dataset_id, update=True) as ds:
        lyr = ds.GetLayer(0)
        f = ogr.Feature(lyr.GetLayerDefn())
        f.SetGeometry(ogr.CreateGeometryFromWkt("POINT EMPTY"))
        lyr.CreateFeature(f)
        f = lyr.GetNextFeature()
        assert f.GetGeometryRef().ExportToWkt() == "POINT EMPTY"
        f["n"] = 1
        lyr.SetFeature(f)
        lyr.ResetReading()
        f = lyr.GetNextFeature()
        assert f["n"] == 1
        assert f.GetGeometryRef().ExportToWkt() == "POINT EMPTY"


@pytest.mark.parametrize(
    "value,expected",
    [
        ("2024/07/01 01:00:00.250+0530", "2024-06-30 19:30:00.250+00"),
        ("2024/12/31 22:00:00-05", "2025-01-01 03:00:00.000+00"),
        ("2024/07/01 10:00:00", "2024/07/01 10:00:00"),
    ],
)
def test_ogr_amigocloud_time_zone(server, value, expected):

    dataset_id = server.add_dataset("t:datetime", "n:integer")
    with open_dataset(dataset_id, update=True) as ds:
        lyr = ds.GetLayer(0)
        f = ogr.Feature(lyr.GetLayerDefn())
        f["t"] = value
        lyr.CreateFeature(f)
        f = lyr.GetNextFeature()
        assert [row["t"] for row in server.rows(dataset_id)] == [expected]
        f["t"] = value
        lyr.SetFeature(f)
        assert [row["t"] for row in server.rows(dataset_id)] == [expected]


def test_ogr_amigocloud_insert_sets_fid(server):

    dataset_id = server.add_dataset("n:integer")
    ds = open_dataset(dataset_id, update=True)
    lyr = ds.GetLayer(0)
    fids = []
    for i in range(3):
        f = ogr.Feature(lyr.GetLayerDefn())
        f["n"] = i
        lyr.CreateFeature(f)
        fids.append(f.GetFID())
    assert len(set(fids)) == 3
    assert [lyr.GetFeature(fid)["n"] for fid in fids] == [0, 1, 2]
    assert len({row["amigo_id"] for row in server.rows(dataset_id)}) == 3


def test_ogr_amigocloud_insert_given_amigo_id(server):

    dataset_id = server.add_dataset("n:integer")
    with open_dataset(dataset_id, update=True) as ds:
        lyr = ds.GetLayer(0)
        f = ogr.Feature(lyr.GetLayerDefn())
        f["amigo_id"] = "0123456789abcdef" * 2
        lyr.CreateFeature(f)
        for invalid in ("short", "g" * 32):
            f["amigo_id"] = invalid
            with pytest.raises(Exception, match="Invalid amigo_id"):
                lyr.CreateFeature(f)
    (row,) = server.rows(dataset_id)
    assert row["amigo_id"] == "0123456789abcdef" * 2


@pytest.mark.parametrize("flush", ["SyncToDisk", "FlushCache", "Close", "ExecuteSQL"])
def test_ogr_amigocloud_insert_error(server, flush):

    dataset_id = server.add_dataset("n:integer")
    ds = open_dataset(dataset_id, update=True)
    lyr = ds.GetLayer(0)
    f = ogr.Feature(lyr.GetLayerDefn())
    f["n"] = 1

    def flush_inserts():
        if flush == "SyncToDisk":
            return lyr.SyncToDisk()
        if flush == "ExecuteSQL":
            return ds.ExecuteSQL("SELECT 1")
        return getattr(ds, flush)()

    lyr.CreateFeature(f)
    server.reply_once("POST", "/submit_change", 403, {"error": "permission denied"})
    with pytest.raises(Exception, match=r"1 feature\(s\) could not be inserted"):
        flush_inserts()
    if flush != "Close":
        lyr.CreateFeature(f)
        flush_inserts()
        assert [row["n"] for row in server.rows(dataset_id)] == [1]


def test_ogr_amigocloud_insert_error_return_codes(server):

    dataset_id = server.add_dataset("n:integer")
    with gdaltest.disable_exceptions(), gdal.quiet_errors():
        ds = open_dataset(dataset_id, update=True)
        lyr = ds.GetLayer(0)
        for flush, expected in (
            (lyr.SyncToDisk, ogr.OGRERR_FAILURE),
            (ds.FlushCache, gdal.CE_Failure),
            (ds.Close, gdal.CE_Failure),
        ):
            lyr.CreateFeature(ogr.Feature(lyr.GetLayerDefn()))
            server.reply_once("POST", "/submit_change", 403, {"error": "denied"})
            assert flush() == expected


@pytest.mark.parametrize("jobs_allowed", [True, False])
def test_ogr_amigocloud_insert_job(server, jobs_allowed):

    server.jobs_allowed = jobs_allowed
    dataset_id = server.add_dataset("n:integer")
    server.datasets[dataset_id]["schema"][0]["nullable"] = False
    ds = open_dataset(dataset_id, update=True)
    lyr = ds.GetLayer(0)
    f = ogr.Feature(lyr.GetLayerDefn())
    f["n"] = 1
    lyr.CreateFeature(f)
    gdal.ErrorReset()
    lyr.SyncToDisk()
    assert gdal.GetLastErrorMsg() == ""
    assert len(server.rows(dataset_id)) == 1

    # All rows are refused because of the second one
    lyr.CreateFeature(f)
    f["n"] = None
    lyr.CreateFeature(f)
    with gdaltest.disable_exceptions(), gdaltest.error_raised(gdal.CE_Failure):
        assert lyr.SyncToDisk() == ogr.OGRERR_FAILURE
    assert len(server.rows(dataset_id)) == 1


@pytest.mark.parametrize("jobs_allowed", [True, False])
def test_ogr_amigocloud_insert_job_timeout(server, jobs_allowed):

    server.jobs_allowed = jobs_allowed
    server.jobs_pending = True
    ds = open_dataset(server.add_dataset("n:integer"), update=True)
    lyr = ds.GetLayer(0)
    lyr.CreateFeature(ogr.Feature(lyr.GetLayerDefn()))
    with gdal.config_option("AMIGOCLOUD_JOB_TIMEOUT", "0.5"), pytest.raises(
        Exception, match="did not finish"
    ):
        lyr.SyncToDisk()


def test_ogr_amigocloud_failed_creation(server):

    # The layer name is the ID of a dataset that must not be changed
    dataset_id = server.add_dataset("n:integer")
    server.reply_once("POST", "/datasets/create", 400, {"schema": ["invalid"]})
    with gdaltest.disable_exceptions(), gdal.quiet_errors():
        ds = gdal.OpenEx("AMIGOCLOUD:1234", gdal.OF_VECTOR | gdal.OF_UPDATE)
        lyr = ds.CreateLayer(str(dataset_id), geom_type=ogr.wkbNone)
        lyr.CreateField(ogr.FieldDefn("n", ogr.OFTInteger))
        f = ogr.Feature(lyr.GetLayerDefn())
        for _ in range(3):
            f.SetFID(-1)
            f["n"] = 1
            assert lyr.CreateFeature(f) == ogr.OGRERR_FAILURE
        assert lyr.GetNextFeature() is None
        assert ds.Close() == gdal.CE_Failure
    assert len(server.sent("POST")) == 1
    assert not server.rows(dataset_id)


def test_ogr_amigocloud_creation_timeout(server):

    server.reply_once("POST", "/datasets/create", 200, {"id": 9999, "name": "new"})
    with gdal.OpenEx("AMIGOCLOUD:1234", gdal.OF_VECTOR | gdal.OF_UPDATE) as ds:
        lyr = ds.CreateLayer("new", geom_type=ogr.wkbNone)
        with gdal.config_option("AMIGOCLOUD_JOB_TIMEOUT", "0.5"):
            with pytest.raises(Exception, match="still not available"):
                lyr.CreateFeature(ogr.Feature(lyr.GetLayerDefn()))
        ds.DeleteLayer(0)


def test_ogr_amigocloud_read_created_layer(server):

    srs = osr.SpatialReference()
    srs.ImportFromEPSG(4326)
    ds = gdal.OpenEx("AMIGOCLOUD:1234", gdal.OF_VECTOR | gdal.OF_UPDATE)
    lyr = ds.CreateLayer("new", srs, ogr.wkbPoint)
    lyr.CreateField(ogr.FieldDefn("n", ogr.OFTInteger))
    for i in range(3):
        f = ogr.Feature(lyr.GetLayerDefn())
        f["n"] = i
        f.SetGeometry(ogr.CreateGeometryFromWkt(f"POINT ({i} {i})"))
        lyr.CreateFeature(f)
    assert lyr.GetFeatureCount() == 3
    assert lyr.GetExtent() == (0, 2, 0, 2)
    assert sorted(f["n"] for f in lyr) == [0, 1, 2]
    assert lyr.GetFeature(f.GetFID())["n"] == 2
    lyr.SetAttributeFilter("n = 1")
    assert [f.GetGeometryRef().ExportToWkt() for f in lyr] == ["POINT (1 1)"]


def test_ogr_amigocloud_layer_name(server):

    dataset_id = server.add_dataset("n:integer")
    ds = open_dataset(dataset_id)
    assert ds.GetLayerByName(str(dataset_id))
    assert ds.GetLayerByName("other") is None

    # Used by ogr2ogr -append and -overwrite with datasets=ID
    ds = open_dataset(dataset_id, update=True)
    assert ds.GetLayerByName("other")
    ds.CreateLayer("new", geom_type=ogr.wkbNone)
    assert ds.GetLayerByName("other") is None


def test_ogr_amigocloud_copy_several_layers(server):

    src_ds = gdal.GetDriverByName("MEM").CreateVector("")
    for name, count in (("a", 1), ("b", 2)):
        lyr = src_ds.CreateLayer(name, geom_type=ogr.wkbNone)
        for _ in range(count):
            lyr.CreateFeature(ogr.Feature(lyr.GetLayerDefn()))
    with gdal.VectorTranslate("AMIGOCLOUD:1234", src_ds, format="AmigoCloud") as ds:
        assert ds.GetLayerCount() == 2
        assert ds.GetLayerByName("b").GetName() == "b"
    assert [
        (dataset["name"], len(server.rows(dataset_id)))
        for dataset_id, dataset in server.datasets.items()
    ] == [("a", 1), ("b", 2)]


@pytest.mark.parametrize(
    "name,expected",
    [
        ("NAME", "name"),
        ("A\u00d1O", "a\u00f1o"),
        ("with space", "with_space"),
        ("a-b.c'd\"e", "a_b_c_d_e"),
        ("\u65e5\u672c", "\u65e5\u672c"),
    ],
)
def test_ogr_amigocloud_launder_field_name(server, name, expected):

    with gdal.OpenEx("AMIGOCLOUD:1234", gdal.OF_VECTOR | gdal.OF_UPDATE) as ds:
        lyr = ds.CreateLayer("new", geom_type=ogr.wkbNone)
        lyr.CreateField(ogr.FieldDefn(name, ogr.OFTInteger))
        f = ogr.Feature(lyr.GetLayerDefn())
        f[0] = 5
        lyr.CreateFeature(f)
    ((dataset_id, dataset),) = server.datasets.items()
    assert dataset["schema"][0]["name"] == expected
    assert server.rows(dataset_id)[0][expected] == 5


def test_ogr_amigocloud_create_schema(server):

    name = 'a "quoted" \\ name'
    with gdal.OpenEx("AMIGOCLOUD:1234", gdal.OF_VECTOR | gdal.OF_UPDATE) as ds:
        lyr = ds.CreateLayer(name, geom_type=ogr.wkbNone)
        for field_type, default in (
            (ogr.OFTString, "'it''s \"5\"'"),
            (ogr.OFTInteger, "5"),
            (ogr.OFTDateTime, "CURRENT_TIMESTAMP"),
        ):
            field = ogr.FieldDefn(f"f{lyr.GetLayerDefn().GetFieldCount()}", field_type)
            field.SetDefault(default)
            lyr.CreateField(field)
        field = ogr.FieldDefn("required", ogr.OFTInteger)
        field.SetNullable(False)
        lyr.CreateField(field)
        with gdaltest.error_raised(gdal.CE_Warning, match="CURRENT_TIMESTAMP"):
            lyr.SyncToDisk()
    (dataset,) = server.datasets.values()
    assert dataset["name"] == name
    schema = dataset["schema"]
    assert [c.get("default") for c in schema[:3]] == ['it\'s "5"', "5", None]
    assert [c["nullable"] for c in schema[:4]] == [True, True, True, False]


@pytest.mark.parametrize("srs", ["EPSG:32633", "EPSG:4269", "+proj=laea +lat_0=5"])
def test_ogr_amigocloud_create_layer_other_srs(server, srs):

    with gdal.OpenEx("AMIGOCLOUD:1234", gdal.OF_VECTOR | gdal.OF_UPDATE) as ds:
        with pytest.raises(Exception, match="-t_srs EPSG:4326"):
            ds.CreateLayer("new", osr.SpatialReference(srs), ogr.wkbPoint)
        ds.CreateLayer("no_geom", osr.SpatialReference(srs), ogr.wkbNone)


@pytest.mark.parametrize(
    "srs", ["EPSG:4326", "OGC:CRS84", "ESRI:GCS_WGS_1984", "+proj=longlat +datum=WGS84"]
)
def test_ogr_amigocloud_create_layer_wgs84(server, srs):

    if srs == "ESRI:GCS_WGS_1984":
        srs = (
            'GEOGCS["GCS_WGS_1984",DATUM["D_WGS_1984",SPHEROID["WGS_1984",6378137,'
            '298.257223563]],PRIMEM["Greenwich",0],UNIT["Degree",0.0174532925199433]]'
        )
    with gdal.OpenEx("AMIGOCLOUD:1234", gdal.OF_VECTOR | gdal.OF_UPDATE) as ds:
        lyr = ds.CreateLayer("new", osr.SpatialReference(srs), ogr.wkbPoint)
        f = ogr.Feature(lyr.GetLayerDefn())
        f.SetGeometry(ogr.CreateGeometryFromWkt("POINT (1 2)"))
        lyr.CreateFeature(f)
    (dataset_id,) = server.datasets
    assert server.rows(dataset_id)[0]["wkb_geometry"] == ewkb("POINT (1 2)")


def test_ogr_amigocloud_create_layer_without_srs(server):

    with gdal.OpenEx("AMIGOCLOUD:1234", gdal.OF_VECTOR | gdal.OF_UPDATE) as ds:
        with gdaltest.error_raised(gdal.CE_Warning, match="no coordinate system"):
            ds.CreateLayer("new", geom_type=ogr.wkbPoint)


def test_ogr_amigocloud_fid(server):

    rows = [{"n": i} for i in range(250)]
    dataset_id = server.add_dataset("n:integer", rows=rows)
    expected = {
        int(row["amigo_id"][:15], 16): row["n"] for row in server.rows(dataset_id)
    }
    with open_dataset(dataset_id) as ds:
        assert {f.GetFID(): f["n"] for f in ds.GetLayer(0)} == expected

    # Without reading the layer first
    ds = open_dataset(dataset_id, update=True)
    lyr = ds.GetLayer(0)
    fids = list(expected)
    server.requests.clear()
    assert [lyr.GetFeature(fid)["n"] for fid in fids[-3:]] == [247, 248, 249]
    f = ogr.Feature(lyr.GetLayerDefn())
    f.SetFID(fids[200])
    f["n"] = 1000
    assert lyr.SetFeature(f) == ogr.OGRERR_NONE
    assert lyr.DeleteFeature(fids[201]) == ogr.OGRERR_NONE
    rows = {row["amigo_id"]: row["n"] for row in server.rows(dataset_id)}
    assert len(rows) == 249
    assert 1000 in rows.values() and 201 not in rows.values()

    # A FID that does not exist must not read the whole dataset
    server.requests.clear()
    for fid in (0, 12345, 1 << 60, -5):
        assert lyr.GetFeature(fid) is None
    assert len(server.requests) <= 4
    with gdaltest.disable_exceptions(), gdal.quiet_errors():
        f.SetFID(12345)
        assert lyr.SetFeature(f) == ogr.OGRERR_NON_EXISTING_FEATURE
        assert lyr.DeleteFeature(12345) == ogr.OGRERR_NON_EXISTING_FEATURE


def test_ogr_amigocloud_ambiguous_fid(server):

    dataset_id = server.add_dataset("n:integer")
    for i in range(3):
        server.insert(dataset_id, f"{i:032x}", {"n": i})
    with open_dataset(dataset_id) as ds:
        assert sorted(f["n"] for f in ds.GetLayer(0)) == [0, 1, 2]
    ds = open_dataset(dataset_id, update=True)
    with pytest.raises(Exception, match="Several rows"):
        ds.GetLayer(0).DeleteFeature(0)
    assert len(server.rows(dataset_id)) == 3


def test_ogr_amigocloud_delete_while_reading(server):

    dataset_id = server.add_dataset("n:integer", rows=[{"n": i} for i in range(250)])
    with gdal.config_option("AMIGOCLOUD_PAGE_SIZE", "100"):
        ds = open_dataset(dataset_id, update=True)
    lyr = ds.GetLayer(0)
    for f in lyr:
        lyr.DeleteFeature(f.GetFID())
    assert server.rows(dataset_id) == []


def test_ogr_amigocloud_update_feature(server):

    row = {"geom": ewkb("POINT (1 2)"), "a": 1, "b": 2}
    dataset_id = server.add_dataset(
        "geom:geometry:POINT", "a:integer", "b:integer", rows=[row]
    )
    ds = open_dataset(dataset_id, update=True)
    lyr = ds.GetLayer(0)
    assert lyr.TestCapability(ogr.OLCUpdateFeature)
    f = lyr.GetNextFeature()

    # Changes made by someone else
    server.db.execute(f"UPDATE dataset_{dataset_id} SET b = 20")

    f["a"] = 10
    f["b"] = 200
    f.SetGeometry(ogr.CreateGeometryFromWkt("POINT (3 4)"))
    i_field = lyr.GetLayerDefn().GetFieldIndex("a")
    assert lyr.UpdateFeature(f, [i_field], [], False) == ogr.OGRERR_NONE
    (row,) = server.rows(dataset_id)
    assert (row["a"], row["b"], row["geom"]) == (10, 20, ewkb("POINT (1 2)"))
    assert lyr.UpdateFeature(f, [], [0], False) == ogr.OGRERR_NONE
    (row,) = server.rows(dataset_id)
    assert (row["a"], row["b"], row["geom"]) == (10, 20, ewkb("POINT (3 4)"))
    assert lyr.UpdateFeature(f, [], [], False) == ogr.OGRERR_NONE


@pytest.mark.parametrize(
    "geometry_type,expected",
    [
        ("POINT", ogr.wkbPoint),
        ("POINTZ", ogr.wkbPoint25D),
        ("MULTIPOLYGON", ogr.wkbMultiPolygon),
        ("GEOMETRY", ogr.wkbUnknown),
    ],
)
def test_ogr_amigocloud_geometry_type(server, geometry_type, expected):

    ds = open_dataset(server.add_dataset(f"geom:geometry:{geometry_type}"))
    assert ds.GetLayer(0).GetGeomType() == expected


def test_ogr_amigocloud_constraints(server):

    dataset_id = server.add_dataset(
        "geom:geometry:POINT",
        "text:string",
        "n:integer",
        "b:boolean",
        "required:integer",
        "t:datetime",
    )
    schema = {c["name"]: c for c in server.datasets[dataset_id]["schema"]}
    schema["geom"]["nullable"] = False
    schema["text"]["default"] = "it's"
    schema["n"]["default"] = "5"
    schema["b"]["default"] = "true"
    schema["t"]["default"] = "something else"
    schema["required"]["nullable"] = False
    ds = open_dataset(dataset_id)
    lyr_defn = ds.GetLayer(0).GetLayerDefn()
    assert not lyr_defn.GetGeomFieldDefn(0).IsNullable()
    fields = [lyr_defn.GetFieldDefn(i) for i in range(lyr_defn.GetFieldCount())]
    assert {f.GetName(): (f.IsNullable(), f.GetDefault()) for f in fields} == {
        "text": (1, "'it''s'"),
        "n": (1, "5"),
        "b": (1, "1"),
        "required": (0, None),
        "t": (1, None),
        "amigo_id": (1, None),
    }


def test_ogr_amigocloud_schema_not_available(server):

    dataset_id = server.add_dataset("geom:geometry:POINT", rows=[{}])
    ds = open_dataset(dataset_id)
    server.reply_once("GET", "/schema", 403, {"detail": "Forbidden"})
    gdal.ErrorReset()
    assert ds.GetLayer(0).GetGeomType() == ogr.wkbUnknown
    assert ds.GetLayer(0).GetFeatureCount() == 1
    assert gdal.GetLastErrorMsg() == ""


@pytest.mark.parametrize("update", [False, True])
def test_ogr_amigocloud_missing_dataset(server, update):

    dataset_id = server.add_dataset("n:integer")
    with pytest.raises(Exception, match="Dataset 5555 not found in project 1234"):
        open_dataset(5555, update=update)
    with pytest.raises(Exception, match="Dataset 5555 not found in project 1234"):
        open_dataset(dataset_id, 5555, update=update)


@pytest.mark.parametrize(
    "column_type,wkt,expected",
    [
        (
            "MULTIPOLYGON",
            "POLYGON ((0 0,0 1,1 1,0 0))",
            "MULTIPOLYGON (((0 0,0 1,1 1,0 0)))",
        ),
        ("MULTIPOINT", "POINT (1 2)", "MULTIPOINT ((1 2))"),
        ("MULTILINESTRING", "LINESTRING (1 2,3 4)", "MULTILINESTRING ((1 2,3 4))"),
        ("POINT", "POINT Z (1 2 3)", "POINT (1 2)"),
        ("POINTZ", "POINT (1 2)", "POINT Z (1 2 0)"),
        ("GEOMETRY", "POINT Z (1 2 3)", "POINT Z (1 2 3)"),
        ("POINT", "LINESTRING (1 2,3 4)", None),
        ("MULTIPOLYGON", "MULTIPOINT ((1 2))", None),
        ("POLYGON", "MULTIPOLYGON (((0 0,0 1,1 1,0 0)))", None),
    ],
)
@gdaltest.disable_exceptions()
def test_ogr_amigocloud_write_geometry_type(server, column_type, wkt, expected):

    dataset_id = server.add_dataset(f"geom:geometry:{column_type}", "n:integer")
    ds = open_dataset(dataset_id, update=True)
    lyr = ds.GetLayer(0)

    def stored():
        return [
            row["geom"] and split_ewkb(row["geom"])[2].ExportToIsoWkt()
            for row in server.rows(dataset_id)
        ]

    f = ogr.Feature(lyr.GetLayerDefn())
    f.SetGeometry(ogr.CreateGeometryFromWkt(wkt))
    with gdal.quiet_errors():
        ret = lyr.CreateFeature(f)
    if expected is None:
        assert ret == ogr.OGRERR_UNSUPPORTED_GEOMETRY_TYPE
        assert "cannot be written in column geom" in gdal.GetLastErrorMsg()
        f.SetGeometry(None)
        assert lyr.CreateFeature(f) == ogr.OGRERR_NONE
    else:
        assert ret == ogr.OGRERR_NONE
    assert lyr.SyncToDisk() == ogr.OGRERR_NONE
    assert stored() == [expected]

    server.db.execute(f"UPDATE dataset_{dataset_id} SET geom = NULL")
    f.SetGeometry(ogr.CreateGeometryFromWkt(wkt))
    with gdal.quiet_errors():
        ret = lyr.SetFeature(f)
    if expected is None:
        assert ret == ogr.OGRERR_UNSUPPORTED_GEOMETRY_TYPE
    else:
        assert ret == ogr.OGRERR_NONE
    assert stored() == [expected]


def test_ogr_amigocloud_warning_during_query(server):

    dataset_id = server.add_dataset("n:integer", rows=[{"n": 1}])
    busy = 503, {"detail": "busy"}
    with gdal.config_options(
        {"GDAL_HTTP_MAX_RETRY": "1", "GDAL_HTTP_RETRY_DELAY": "0.01"}
    ), gdal.quiet_errors():
        server.reply_once("GET", "/sql", *busy)
        ds = open_dataset(dataset_id)
        server.reply_once("GET", "/sql", *busy)
        with ds.ExecuteSQL(f"SELECT n FROM dataset_{dataset_id}") as lyr:
            assert [f["n"] for f in lyr] == [1]


def test_ogr_amigocloud_token_not_in_messages(server):

    dataset_id = server.add_dataset("n:integer", rows=[{"n": 1}])
    messages = []

    def handler(level, number, message):
        messages.append(message)

    busy = 503, {"detail": "busy", "next": f"{server.url}?token={TOKEN}"}
    with gdal.config_options(
        {
            "CPL_DEBUG": "ON",
            "GDAL_HTTP_MAX_RETRY": "1",
            "GDAL_HTTP_RETRY_DELAY": "0.01",
        }
    ), gdaltest.error_handler(handler):
        gdal.SetCurrentErrorHandlerCatchDebug(True)
        server.reply_once("GET", "/sql", *busy)
        ds = open_dataset(dataset_id, update=True)
        lyr = ds.GetLayer(0)
        lyr.DeleteFeature(lyr.GetNextFeature().GetFID())
        ds.DeleteLayer(0)
        ds.Close()
    assert any("Retrying" in message for message in messages)
    assert any("Fetch(" in message for message in messages)
    assert not [message for message in messages if TOKEN in message]


def test_ogr_amigocloud_retry(server):

    dataset_id = server.add_dataset("n:integer", rows=[{"n": 1}])
    ds = open_dataset(dataset_id, update=True)
    lyr = ds.GetLayer(0)
    lyr.GetLayerDefn()
    busy = 503, {"detail": "busy"}
    with gdal.config_option("GDAL_HTTP_RETRY_DELAY", "0.01"), gdal.quiet_errors():
        for _ in range(3):
            server.reply_once("GET", "/sql", *busy)
        assert lyr.GetFeatureCount() == 1

        # Changes are not sent twice
        fid = lyr.GetNextFeature().GetFID()
        server.reply_once("POST", "/sql", *busy)
        server.requests.clear()
        with pytest.raises(Exception, match="busy"):
            lyr.DeleteFeature(fid)
        assert len(server.sent("POST")) == 1

        # The configuration options of the user are respected
        with gdal.config_option("GDAL_HTTP_MAX_RETRY", "0"):
            server.reply_once("GET", "/sql", *busy)
            with pytest.raises(Exception, match="busy"):
                ds.ExecuteSQL("SELECT 1")


def test_ogr_amigocloud_retry_delay(server):

    ds = open_dataset(server.add_dataset("n:integer"))
    server.reply_once("GET", "/sql", 503, {"detail": "busy"})
    start = time.time()
    with gdal.quiet_errors():
        assert ds.GetLayer(0).GetFeatureCount() == 0
    assert time.time() - start < 10


@pytest.mark.parametrize(
    "status,reply,expected",
    [
        (400, {"query": "SELECT 1", "error": "\n reason\n"}, "reason"),
        (200, {"query": "SELECT 1", "error": "reason"}, "reason"),
        (200, {"error": ["reason", "other"]}, "reason"),
        (403, {"detail": "reason"}, "reason"),
        (400, {"schema": ["not valid"], "error_code": "x"}, "schema: not valid"),
        (500, "<html><body>long page</body></html>", "HTML page instead of data"),
        (400, "x" * 1000, "x" * 200),
    ],
)
@gdaltest.disable_exceptions()
def test_ogr_amigocloud_error_message(server, status, reply, expected):

    ds = open_dataset(server.add_dataset("n:integer"))
    server.reply_once("GET", "/sql", status, reply)
    with gdal.quiet_errors(), gdal.config_option("GDAL_HTTP_MAX_RETRY", "0"):
        assert ds.ExecuteSQL("SELECT 1") is None
    assert gdal.GetLastErrorMsg() == f"Error returned by server: {expected}"


def test_ogr_amigocloud_connection_reused(server):

    dataset_id = server.add_dataset("n:integer", rows=[{"n": i} for i in range(3)])
    ds = open_dataset(dataset_id, update=True)
    lyr = ds.GetLayer(0)
    for f in lyr:
        f["n"] = 10
        lyr.SetFeature(f)
    assert lyr.GetFeatureCount() == 3
    assert len(server.requests) > 5
    assert server.connections == 1

    # DELETE requests use another connection
    ds.DeleteLayer(0)
    assert server.connections == 2
    with ds.ExecuteSQL("SELECT 1 AS n") as lyr:
        assert lyr.GetNextFeature()["n"] == 1


def test_ogr_amigocloud_insert_in_chunks(server):

    dataset_id = server.add_dataset("name:string", "n:integer")
    with gdal.config_option("AMIGOCLOUD_MAX_CHUNK_SIZE", "0.01"):
        ds = open_dataset(dataset_id, update=True)
    lyr = ds.GetLayer(0)
    f = ogr.Feature(lyr.GetLayerDefn())
    for i in range(35):
        f["name"] = "x" * 1000
        f["n"] = i
        lyr.CreateFeature(f)
    assert len(server.sent("POST")) == 3
    assert ds.Close() == gdal.CE_None
    assert len(server.sent("POST")) == 4
    assert sorted(row["n"] for row in server.rows(dataset_id)) == list(range(35))


def test_ogr_amigocloud_insert_chunk_refused(server):

    dataset_id = server.add_dataset("n:integer")
    with gdal.config_option("AMIGOCLOUD_MAX_CHUNK_SIZE", "0"):
        ds = open_dataset(dataset_id, update=True)
    lyr = ds.GetLayer(0)
    server.reply_once("POST", "/submit_change", 403, {"error": "denied"})
    with pytest.raises(Exception, match=r"1 feature\(s\) could not be inserted"):
        lyr.CreateFeature(ogr.Feature(lyr.GetLayerDefn()))


@pytest.mark.parametrize("jobs_allowed", [True, False])
def test_ogr_amigocloud_add_field(server, jobs_allowed):

    server.jobs_allowed = jobs_allowed
    dataset_id = server.add_dataset("n:integer", rows=[{"n": 1}])
    ds = open_dataset(dataset_id, update=True)
    lyr = ds.GetLayer(0)
    assert lyr.TestCapability(ogr.OLCCreateField)

    # Refused by the server, since there are rows
    field = ogr.FieldDefn("New Field", ogr.OFTString)
    field.SetNullable(False)
    with pytest.raises(Exception, match="Job failed"):
        lyr.CreateField(field)
    assert lyr.GetLayerDefn().GetFieldIndex("new_field") == -1

    # The previous failure must not be mistaken for a new one
    field.SetNullable(True)
    field.SetDefault("'abc'")
    assert lyr.CreateField(field) == ogr.OGRERR_NONE
    column = server.datasets[dataset_id]["schema"][-1]
    assert (column["name"], column["type"]) == ("new_field", "string")
    assert column["default"] == "abc"
    f = lyr.GetNextFeature()
    f["new_field"] = "x"
    lyr.SetFeature(f)
    assert server.rows(dataset_id)[0]["new_field"] == "x"

    with pytest.raises(Exception, match="already a field"):
        lyr.CreateField(field)


@pytest.mark.parametrize(
    "sql",
    ["DELETE FROM {}", "UPDATE {} SET n = 5", "/* a */ INSERT INTO {}(n) VALUES (5)"],
)
def test_ogr_amigocloud_sql_read_only(server, sql):

    dataset_id = server.add_dataset("n:integer", rows=[{"n": 1}])
    ds = open_dataset(dataset_id)
    with pytest.raises(Exception, match="read-only"):
        ds.ExecuteSQL(sql.format(f"dataset_{dataset_id}"))
    assert [row["n"] for row in server.rows(dataset_id)] == [1]


def test_ogr_amigocloud_field_types(server):

    types = {
        "d": (ogr.OFTDate, ogr.OFSTNone, "date", "2024/07/01"),
        "t": (ogr.OFTTime, ogr.OFSTNone, "time", "10:20:30"),
        "dt": (ogr.OFTDateTime, ogr.OFSTNone, "datetime", "2024/07/01 10:20:30"),
        "b": (ogr.OFTInteger, ogr.OFSTBoolean, "boolean", 1),
        "big": (ogr.OFTInteger64, ogr.OFSTNone, "bigint", 1 << 40),
        "x": (ogr.OFTReal, ogr.OFSTNone, "float", 1.5),
    }
    src_ds = gdal.GetDriverByName("MEM").CreateVector("")
    src_lyr = src_ds.CreateLayer("new", geom_type=ogr.wkbNone)
    for name, (field_type, subtype, _, _) in types.items():
        field = ogr.FieldDefn(name, field_type)
        field.SetSubType(subtype)
        if name == "b":
            field.SetDefault("1")
        src_lyr.CreateField(field)
    f = ogr.Feature(src_lyr.GetLayerDefn())
    for name, (_, _, _, value) in types.items():
        f[name] = value
    src_lyr.CreateFeature(f)
    gdal.VectorTranslate("AMIGOCLOUD:1234", src_ds, format="AmigoCloud")

    ((dataset_id, dataset),) = server.datasets.items()
    schema = {column["name"]: column for column in dataset["schema"]}
    assert schema["b"]["default"] == "true"
    ds = open_dataset(dataset_id)
    lyr = ds.GetLayer(0)
    lyr_defn = lyr.GetLayerDefn()
    f = lyr.GetNextFeature()
    for name, (field_type, subtype, server_type, value) in types.items():
        field = lyr_defn.GetFieldDefn(lyr_defn.GetFieldIndex(name))
        assert schema[name]["type"] == server_type
        assert (field.GetType(), field.GetSubType()) == (field_type, subtype)
        assert f[name] == value


@pytest.mark.parametrize("field_type", [ogr.OFTStringList, ogr.OFTBinary])
def test_ogr_amigocloud_unsupported_field_type(server, field_type):

    with gdal.OpenEx("AMIGOCLOUD:1234", gdal.OF_VECTOR | gdal.OF_UPDATE) as ds:
        lyr = ds.CreateLayer("new", geom_type=ogr.wkbNone)
        with pytest.raises(Exception, match="Can't create field"):
            lyr.CreateField(ogr.FieldDefn("f", field_type))
        assert lyr.GetLayerDefn().GetFieldCount() == 0


def test_ogr_amigocloud_unexpected_row(server):

    ds = open_dataset(server.add_dataset("n:integer"))
    reply = {"columns": [{"name": "n", "type": "integer"}], "data": [{"n": 1}, None]}
    server.reply_once("GET", "/sql", 200, reply)
    with ds.ExecuteSQL("SELECT 1 AS n") as lyr:
        assert lyr.GetNextFeature()["n"] == 1
        with pytest.raises(Exception, match="Unexpected row"):
            lyr.GetNextFeature()


def test_ogr_amigocloud_json_values(server):

    values = [{"a": [1, "\u00e9"]}, [1, 2], None]
    rows = [{"j": json.dumps(value), "n": i} for i, value in enumerate(values)]
    dataset_id = server.add_dataset("j:json", "n:integer", rows=rows)
    ds = open_dataset(dataset_id)
    for f in ds.GetLayer(0):
        value = values[f["n"]]
        assert (f["j"] and json.loads(f["j"])) == value


@pytest.mark.parametrize("ids", ["{0}, {1}", "{0},,{1}", ",{0}"])
def test_ogr_amigocloud_empty_dataset_id(server, ids):

    ids = ids.format(server.add_dataset("n:integer"), server.add_dataset("n:integer"))
    with pytest.raises(Exception, match="Empty dataset ID"):
        ogr.Open(f"AMIGOCLOUD:1234 datasets={ids}")


def test_ogr_amigocloud_export_amigo_id(server, tmp_vsimem):

    dataset_id = server.add_dataset("n:integer", rows=[{"n": 1}, {"n": 2}])
    ds = open_dataset(dataset_id)
    assert ds.GetLayer(0).GetFIDColumn() == ""
    if gdal.GetDriverByName("GPKG") is None:
        pytest.skip("GPKG driver not available")
    with gdal.VectorTranslate(tmp_vsimem / "out.gpkg", ds, format="GPKG") as out_ds:
        exported = {f["amigo_id"]: f["n"] for f in out_ds.GetLayer(0)}
    assert exported == {row["amigo_id"]: row["n"] for row in server.rows(dataset_id)}


@pytest.mark.parametrize(
    "option,connection,config",
    [(TOKEN, "wrong", "wrong"), (None, TOKEN, "wrong"), (None, None, TOKEN)],
)
def test_ogr_amigocloud_api_key(server, option, connection, config):

    name = f"AMIGOCLOUD:1234 datasets={server.add_dataset('n:integer')}"
    if connection:
        name += f" AMIGOCLOUD_API_KEY={connection}"
    with gdal.config_option("AMIGOCLOUD_API_KEY", config):
        assert gdal.OpenEx(
            name,
            gdal.OF_VECTOR,
            open_options={"AMIGOCLOUD_API_KEY": option} if option else {},
        )


def test_ogr_amigocloud_api_url(server):

    dataset_id = server.add_dataset("n:integer", rows=[{"n": 1}])
    with gdal.config_option("AMIGOCLOUD_API_URL", "http://127.0.0.1:1/api/v1"):
        ds = open_dataset(dataset_id, open_options={"AMIGOCLOUD_API_URL": server.url})
        assert ds.GetLayer(0).GetFeatureCount() == 1


@pytest.mark.require_geos
def test_ogr_amigocloud_count_with_spatial_filter(server):

    points = [{"geom": ewkb(f"POINT ({x} {y})")} for x in range(5) for y in range(5)]
    ds = open_dataset(server.add_dataset("geom:geometry:POINT", rows=points))
    lyr = ds.GetLayer(0)
    assert lyr.TestCapability(ogr.OLCFastFeatureCount)

    lyr.SetSpatialFilterRect(0.5, 0.5, 2.5, 2.5)
    assert lyr.TestCapability(ogr.OLCFastFeatureCount)
    assert lyr.GetFeatureCount() == len(list(lyr)) == 4

    # Triangle
    lyr.SetSpatialFilter(ogr.CreateGeometryFromWkt("POLYGON ((0 0,0 4,4 0,0 0))"))
    assert lyr.GetFeatureCount() == len(list(lyr)) == 15

    # The bounding box of the line intersects the rectangle, but not the line
    line = [{"geom": ewkb("LINESTRING (0 0,0 10,10 10)")}]
    ds = open_dataset(server.add_dataset("geom:geometry:LINESTRING", rows=line))
    lyr = ds.GetLayer(0)
    lyr.SetSpatialFilterRect(5, 1, 6, 2)
    assert lyr.GetFeatureCount() == len(list(lyr)) == 0


TRIANGLE = "POLYGON ((0 0,0 4,4 0,0 0))"


@pytest.mark.require_geos
def test_ogr_amigocloud_spatial_filter_on_server(server):

    points = [{"geom": ewkb(f"POINT ({x} {y})")} for x in range(5) for y in range(5)]
    ds = open_dataset(server.add_dataset("geom:geometry:POINT", rows=points))
    lyr = ds.GetLayer(0)
    lyr.SetSpatialFilter(ogr.CreateGeometryFromWkt(TRIANGLE))
    assert lyr.TestCapability(ogr.OLCFastFeatureCount)

    server.requests.clear()
    assert lyr.GetFeatureCount() == 15
    (request,) = server.requests
    assert "COUNT(*)" in request[2]["query"]
    assert "ST_Intersects" in request[2]["query"]

    server.requests.clear()
    assert len(list(lyr)) == 15
    assert "ST_Intersects" in server.requests[0][2]["query"]

    # With an attribute filter
    lyr.SetAttributeFilter("amigo_id = 'x' OR amigo_id <> 'x'")
    assert lyr.GetFeatureCount() == len(list(lyr)) == 15

    # The answer of the server is used, even if GDAL would not agree
    server.db.create_function("ST_Intersects", 2, lambda *args: True)
    assert lyr.GetFeatureCount() == len(list(lyr)) == 25


@pytest.mark.require_geos
@pytest.mark.parametrize(
    "wkt",
    [
        "MULTIPOLYGON (((0 0,0 2,2 2,2 0,0 0)),((1 1,1 3,3 3,3 1,1 1)))",
        "GEOMETRYCOLLECTION (POINT (1 1),LINESTRING (0 0,1 1))",
    ],
)
def test_ogr_amigocloud_spatial_filter_refused(server, wkt):

    # The refused row is on the second page
    rows = [{"n": i, "geom": ewkb("POINT (1 1)")} for i in range(2)]
    rows += [{"n": 2, "geom": ewkb("POINT (3 3)")}, {"n": 3, "geom": ewkb(wkt)}]
    dataset_id = server.add_dataset("n:integer", "geom:geometry:GEOMETRY", rows=rows)
    for i, row in enumerate(server.rows(dataset_id)):
        server.db.execute(
            f"UPDATE dataset_{dataset_id} SET amigo_id = ? WHERE n = ?",
            (f"{i:032x}", row["n"]),
        )
    with gdal.config_option("AMIGOCLOUD_PAGE_SIZE", "2"):
        ds = open_dataset(dataset_id)
    lyr = ds.GetLayer(0)

    # Same result as when GDAL does everything
    local_ds = ogr.GetDriverByName("MEM").CreateDataSource("")
    local = local_ds.CreateLayer("local")
    for f in lyr:
        copy = ogr.Feature(local.GetLayerDefn())
        copy.SetGeometry(f.GetGeometryRef().Clone())
        local.CreateFeature(copy)
    triangle = ogr.CreateGeometryFromWkt(TRIANGLE)
    local.SetSpatialFilter(triangle)
    with gdal.quiet_errors():
        expected = len(list(local))

    lyr.SetSpatialFilter(triangle)
    server.requests.clear()
    with gdal.quiet_errors():
        gdal.ErrorReset()
        assert len(list(lyr)) == expected
        assert "returned by server" not in gdal.GetLastErrorMsg()
    used = ["ST_Intersects" in request[2]["query"] for request in server.requests]
    assert True in used and used == sorted(used, reverse=True) and not used[-1]
    lyr.SetSpatialFilter(None)
    lyr.SetSpatialFilter(triangle)
    with gdal.quiet_errors():
        assert lyr.GetFeatureCount() == expected

    # The exact filter is tried again with another filter
    lyr.SetSpatialFilterRect(2.9, 2.9, 3.1, 3.1)
    server.requests.clear()
    lyr.GetNextFeature()
    assert "ST_Intersects" in server.requests[0][2]["query"]


@pytest.mark.require_geos
@pytest.mark.parametrize(
    "wkt",
    [
        ogr.CreateGeometryFromWkt("POINT (2 2)").Buffer(1.5, 100).ExportToWkt(),
        "POLYGON ((0 0,4 4,4 0,0 4,0 0))",
        "POLYGON ((2 2,2 2,2 2,2 2,2 2))",
        "GEOMETRYCOLLECTION (POLYGON ((0 0,0 4,4 0,0 0)))",
    ],
    ids=["too large", "invalid", "no area", "collection"],
)
def test_ogr_amigocloud_spatial_filter_bounding_box_only(server, wkt):

    points = [{"geom": ewkb(f"POINT ({x} {y})")} for x in range(5) for y in range(5)]
    ds = open_dataset(server.add_dataset("geom:geometry:POINT", rows=points))
    lyr = ds.GetLayer(0)
    lyr.SetSpatialFilter(ogr.CreateGeometryFromWkt(wkt))
    server.requests.clear()
    with gdal.quiet_errors():
        count = len(list(lyr))
        assert 0 < count < 25
        assert lyr.GetFeatureCount() == count
    assert not [r for r in server.requests if "ST_Intersects" in r[2]["query"]]


@pytest.mark.require_geos
def test_ogr_amigocloud_spatial_filter_url_size(server):

    # Each part fits in the URL, but not all of them
    names = [f"a_column_{i}" for i in range(60)]
    dataset_id = server.add_dataset(
        "geom:geometry:POINT",
        *[f"{name}:integer" for name in names],
        rows=[{"geom": ewkb("POINT (2 2)"), names[0]: 5}],
    )
    ds = open_dataset(dataset_id)
    lyr = ds.GetLayer(0)
    lyr.SetIgnoredFields([names[-1]])
    circle = ogr.CreateGeometryFromWkt("POINT (2 2)").Buffer(1.5, 18)
    lyr.SetSpatialFilter(circle)
    server.requests.clear()
    assert [f[names[0]] for f in lyr] == [5]
    assert "ST_Intersects" in server.requests[0][2]["query"]
    query = "a_column_0 IN (" + ",".join(str(i) for i in range(400)) + ")"
    lyr.SetAttributeFilter(query)
    assert [f[names[0]] for f in lyr] == [5]
    assert lyr.GetFeatureCount() == 1


def test_ogr_amigocloud_ignored_fields(server):

    rows = [{"geom": ewkb(f"POINT ({i} {i})"), "a": i, "b": i} for i in range(3)]
    dataset_id = server.add_dataset(
        "geom:geometry:POINT", "a:integer", "b:integer", rows=rows
    )
    ds = open_dataset(dataset_id, update=True)
    lyr = ds.GetLayer(0)
    assert lyr.TestCapability(ogr.OLCIgnoreFields)
    lyr.GetNextFeature()
    lyr.SetIgnoredFields(["b", "OGR_GEOMETRY"])
    server.requests.clear()
    f = lyr.GetNextFeature()
    (request,) = server.requests
    assert '"a"' in request[2]["query"]
    assert '"b"' not in request[2]["query"] and "geom" not in request[2]["query"]
    assert f["a"] in (0, 1, 2) and f["amigo_id"]
    assert not f.IsFieldSet("b") and f.GetGeometryRef() is None

    # The other columns are not erased
    f["a"] = 10
    lyr.SetFeature(f)
    row = next(row for row in server.rows(dataset_id) if row["a"] == 10)
    assert row["b"] in (0, 1, 2) and row["geom"]

    # The spatial filter needs the geometry
    lyr.SetSpatialFilterRect(0.5, 0.5, 1.5, 1.5)
    assert len(list(lyr)) == 1

    lyr.SetSpatialFilter(None)
    lyr.SetIgnoredFields([])
    assert all(f.GetGeometryRef() and f.IsFieldSet("b") for f in lyr)


def test_ogr_amigocloud_ignored_fields_many_columns(server):

    names = [f"a_quite_long_column_name_{i}" for i in range(200)]
    dataset_id = server.add_dataset(
        *[f"{name}:integer" for name in names], rows=[{names[0]: 5}]
    )
    ds = open_dataset(dataset_id)
    lyr = ds.GetLayer(0)
    lyr.SetIgnoredFields([names[1]])
    assert lyr.GetNextFeature()[names[0]] == 5


def test_ogr_amigocloud_generated_values(server):

    dataset_id = server.add_dataset("objectid:integer", "uuid:string")
    schema = server.datasets[dataset_id]["schema"]
    schema[0].update(nullable=False, default="SEQUENCE")
    schema[1].update(nullable=False, default="GENERATE_UUID")
    ds = open_dataset(dataset_id)
    lyr_defn = ds.GetLayer(0).GetLayerDefn()
    for i in range(2):
        assert lyr_defn.GetFieldDefn(i).IsNullable()
        assert lyr_defn.GetFieldDefn(i).GetDefault() is None


def test_ogr_amigocloud_open_project(server):

    ids = [
        server.add_dataset("n:integer", name=f"dataset {i}", rows=[{"n": i}])
        for i in range(120)
    ]
    ids.append(server.add_dataset("n:integer", name="dataset 5"))
    server.requests.clear()
    ds = gdal.OpenEx("AMIGOCLOUD:1234", gdal.OF_VECTOR)
    assert ds.GetLayerCount() == 121
    # Definitions are read later
    assert len(server.requests) <= 3
    lyr = ds.GetLayerByName("dataset 110")
    assert lyr.GetName() == lyr.GetDescription() == "dataset 110"
    assert lyr.GetNextFeature()["n"] == 110
    assert ds.GetLayer(120).GetName() == f"dataset 5_{ids[-1]}"
    assert ds.GetLayer(120).GetFeatureCount() == 0
    assert ds.GetLayerByName("missing") is None


def test_ogr_amigocloud_open_project_for_update(server):

    dataset_id = server.add_dataset("n:integer", name="test", rows=[{"n": 1}])
    ds = gdal.OpenEx("AMIGOCLOUD:1234", gdal.OF_VECTOR | gdal.OF_UPDATE)
    assert ds.GetLayerCount() == 0

    # Must not delete the dataset with the same name
    src_ds = gdal.GetDriverByName("MEM").CreateVector("")
    src_ds.CreateLayer("test", geom_type=ogr.wkbNone)
    gdal.VectorTranslate(
        "AMIGOCLOUD:1234", src_ds, format="AmigoCloud", accessMode="overwrite"
    )
    assert len(server.datasets) == 2
    assert len(server.rows(dataset_id)) == 1


def test_ogr_amigocloud_project_without_list(server):

    server.add_dataset("n:integer")
    server.reply_once("GET", "/datasets/", 403, {"detail": "Forbidden"})
    with gdaltest.error_raised(gdal.CE_Warning, match="Cannot list"):
        ds = gdal.OpenEx("AMIGOCLOUD:1234", gdal.OF_VECTOR)
    assert ds.GetLayerCount() == 0
    with ds.ExecuteSQL("SELECT 1 AS n") as lyr:
        assert lyr.GetNextFeature()["n"] == 1


def test_ogr_amigocloud_small_pages(server):

    dataset_id = server.add_dataset("n:integer", rows=[{"n": i} for i in range(7)])
    server.max_page_size = 3
    ds = open_dataset(dataset_id)
    server.requests.clear()
    assert sorted(f["n"] for f in ds.GetLayer(0)) == list(range(7))
    assert len([r for r in server.requests if "ORDER BY" in r[2].get("query", "")]) == 3
    sql = f"SELECT n FROM dataset_{dataset_id} ORDER BY n"
    with ds.ExecuteSQL(sql) as lyr:
        assert [f["n"] for f in lyr] == list(range(7))


def test_ogr_amigocloud_fid64(server):

    dataset_id = server.add_dataset("n:integer", rows=[{"n": 1}])
    ds = open_dataset(dataset_id)
    assert ds.GetLayer(0).GetMetadataItem("OLMD_FID64") == "YES"
    with ds.ExecuteSQL(f"SELECT * FROM dataset_{dataset_id}") as lyr:
        assert lyr.GetMetadataItem("OLMD_FID64") == "YES"
