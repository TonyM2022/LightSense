"""LightSense 本地 PC 驾驶舱 SQLite 存储层、设备同步入库、CSV 导入与演示数据生成。"""

from __future__ import annotations

import csv
import io
import math
import random
import re
import sqlite3
import time
from datetime import datetime, timedelta, timezone
from pathlib import Path
from typing import Any

from analytics import CODE_TO_PT, NAME_TO_VERDICT, PT_CODES, TZ_CN, summarize_inspection

DB_PATH = Path(__file__).resolve().parent / "campus_light.db"

ROOM_RE = re.compile(r"^([A-Za-z\u4e00-\u9fff]+?)(\d)(\d{2})$")
LABEL_PT_RE = re.compile(r"^(.+?)-(C|LF|RF|LB|RB)$", re.IGNORECASE)


def parse_room_code(room_code: str) -> tuple[str, int, int]:
    """将教室号解析为 (楼栋名, 楼层, 教室列号)。如 A302 -> ('A栋', 3, 2)。"""
    code = (room_code or "").strip()
    if not code:
        return ("未分组", 1, 1)
    if re.match(r"^Z\d+$", code, re.IGNORECASE):
        num = int(re.sub(r"\D", "", code) or "1")
        return ("待绑定(OLED)", 1, min(num, 12))
    m = ROOM_RE.match(code)
    if m:
        prefix, floor_s, col_s = m.group(1), m.group(2), m.group(3)
        building = f"{prefix.upper()}栋" if len(prefix) == 1 and prefix.isascii() else prefix
        return (building, int(floor_s), max(1, int(col_s)))
    return ("其他教室", 1, 1)


def get_conn(db_path: Path = DB_PATH) -> sqlite3.Connection:
    conn = sqlite3.connect(str(db_path))
    conn.row_factory = sqlite3.Row
    conn.execute("PRAGMA foreign_keys = ON")
    return conn


def init_db(db_path: Path = DB_PATH) -> None:
    with get_conn(db_path) as conn:
        conn.executescript(
            """
            CREATE TABLE IF NOT EXISTS rooms (
                room_code TEXT PRIMARY KEY,
                building  TEXT NOT NULL,
                floor     INTEGER NOT NULL,
                col_idx   INTEGER NOT NULL,
                is_demo   INTEGER NOT NULL DEFAULT 0
            );

            CREATE TABLE IF NOT EXISTS inspections (
                id             INTEGER PRIMARY KEY AUTOINCREMENT,
                dedup_key      TEXT UNIQUE NOT NULL,
                device_task_id INTEGER NOT NULL DEFAULT 0,
                room_code      TEXT NOT NULL,
                scene          TEXT NOT NULL DEFAULT '',
                inspector      TEXT NOT NULL DEFAULT '',
                status         INTEGER NOT NULL DEFAULT 1,
                epoch          INTEGER NOT NULL DEFAULT 0,
                is_demo        INTEGER NOT NULL DEFAULT 0,
                created_at     INTEGER NOT NULL
            );

            CREATE TABLE IF NOT EXISTS measurements (
                id          INTEGER PRIMARY KEY AUTOINCREMENT,
                dedup_key   TEXT UNIQUE NOT NULL,
                insp_id     INTEGER,
                room_code   TEXT NOT NULL DEFAULT '',
                label       TEXT NOT NULL,
                point_code  INTEGER NOT NULL DEFAULT 0,
                epoch       INTEGER NOT NULL DEFAULT 0,
                ts          INTEGER NOT NULL DEFAULT 0,
                windows     INTEGER NOT NULL DEFAULT 29,
                m_mean      REAL NOT NULL DEFAULT 0,
                m_max       REAL NOT NULL DEFAULT 0,
                fi          REAL NOT NULL DEFAULT 0,
                pst         REAL NOT NULL DEFAULT 0,
                pst_max     REAL NOT NULL DEFAULT 0,
                svm         REAL,
                svm_max     REAL,
                vavg        INTEGER,
                freq        REAL NOT NULL DEFAULT 0,
                verdict     INTEGER NOT NULL DEFAULT 0,
                is_demo     INTEGER NOT NULL DEFAULT 0,
                FOREIGN KEY(insp_id) REFERENCES inspections(id) ON DELETE SET NULL
            );

            CREATE INDEX IF NOT EXISTS idx_meas_room ON measurements(room_code, epoch);
            CREATE INDEX IF NOT EXISTS idx_meas_insp ON measurements(insp_id);
            CREATE INDEX IF NOT EXISTS idx_insp_room ON inspections(room_code, epoch);
            """
        )


def ensure_room(conn: sqlite3.Connection, room_code: str, is_demo: int = 0) -> None:
    code = (room_code or "").strip()
    if not code:
        return
    building, floor, col_idx = parse_room_code(code)
    conn.execute(
        """
        INSERT INTO rooms(room_code, building, floor, col_idx, is_demo)
        VALUES(?, ?, ?, ?, ?)
        ON CONFLICT(room_code) DO UPDATE SET
            is_demo = CASE WHEN excluded.is_demo = 0 THEN 0 ELSE rooms.is_demo END
        """,
        (code, building, floor, col_idx, is_demo),
    )


def ingest_device_payload(
    inspect_json: dict[str, Any],
    classroom_json: dict[str, Any],
    db_path: Path = DB_PATH,
) -> dict[str, int]:
    """将设备 /api/inspect 与 /api/classroom 响应增量去重写入 SQLite。"""
    now = int(time.time())
    tasks_added = 0
    recs_added = 0
    task_id_map: dict[int, tuple[int, str]] = {}

    with get_conn(db_path) as conn:
        for t in inspect_json.get("tasks") or []:
            dev_tid = int(t.get("id") or 0)
            room = str(t.get("room") or "").strip()
            if not room:
                continue
            epoch = int(t.get("epoch") or 0)
            ensure_room(conn, room, is_demo=0)
            dedup = f"dev_task:{room}:{dev_tid}:{epoch}"
            cur = conn.execute("SELECT id FROM inspections WHERE dedup_key = ?", (dedup,))
            row = cur.fetchone()
            if row:
                insp_id = int(row["id"])
                conn.execute(
                    "UPDATE inspections SET status=?, scene=?, inspector=? WHERE id=?",
                    (int(t.get("status") or 0), str(t.get("scene") or ""), str(t.get("ins") or ""), insp_id),
                )
            else:
                cur = conn.execute(
                    """
                    INSERT INTO inspections(dedup_key, device_task_id, room_code, scene, inspector, status, epoch, is_demo, created_at)
                    VALUES(?, ?, ?, ?, ?, ?, ?, 0, ?)
                    """,
                    (
                        dedup,
                        dev_tid,
                        room,
                        str(t.get("scene") or ""),
                        str(t.get("ins") or ""),
                        int(t.get("status") or 0),
                        epoch,
                        now,
                    ),
                )
                insp_id = int(cur.lastrowid)
                tasks_added += 1
            task_id_map[dev_tid] = (insp_id, room)

        for r in classroom_json.get("records") or []:
            lb = str(r.get("lb") or "").strip()
            dev_tid = int(r.get("tid") or 0)
            pc = int(r.get("pc") or 0)
            epoch = int(r.get("tea") or 0)
            ts = int(r.get("ts") or 0)

            insp_id = None
            room = ""
            if dev_tid and dev_tid in task_id_map:
                insp_id, room = task_id_map[dev_tid]
            else:
                m = LABEL_PT_RE.match(lb)
                if m:
                    room = m.group(1)
                    if pc == 0:
                        pc = CODE_TO_PT.get(m.group(2).upper(), 0)
            if room:
                ensure_room(conn, room, is_demo=0)

            dedup = f"dev_rec:{lb}:{epoch}:{ts}:{dev_tid}:{pc}"
            cur = conn.execute(
                """
                INSERT OR IGNORE INTO measurements(
                    dedup_key, insp_id, room_code, label, point_code, epoch, ts, windows,
                    m_mean, m_max, fi, pst, pst_max, svm, svm_max, vavg, freq, verdict, is_demo
                ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 0)
                """,
                (
                    dedup,
                    insp_id,
                    room,
                    lb,
                    pc,
                    epoch,
                    ts,
                    int(r.get("w") or 29),
                    float(r.get("m") or 0.0),
                    float(r.get("mx") or 0.0),
                    float(r.get("fi") or 0.0),
                    float(r.get("p") or 0.0),
                    float(r.get("px") or 0.0),
                    float(r["s"]) if r.get("s") is not None else None,
                    float(r["sx"]) if r.get("sx") is not None else None,
                    int(r["va"]) if r.get("va") is not None else None,
                    float(r.get("f") or 0.0),
                    int(r.get("v") or 0),
                ),
            )
            if cur.rowcount > 0:
                recs_added += 1

        # 如果某次巡检任务本身 epoch=0 (OLED 离线发起), 用其下属记录的最大 epoch 回填
        conn.execute(
            """
            UPDATE inspections
            SET epoch = COALESCE(
                (SELECT MAX(epoch) FROM measurements WHERE measurements.insp_id = inspections.id AND epoch > 0),
                epoch
            )
            WHERE epoch = 0
            """
        )

    return {"tasks_added": tasks_added, "records_added": recs_added}


def ingest_csv_text(csv_text: str, db_path: Path = DB_PATH) -> dict[str, int]:
    """解析 LightSense 导出的 classroom.csv 并自动按 (教室, 日期) 聚合 5 点巡检。"""
    reader = csv.DictReader(io.StringIO(csv_text.lstrip("\ufeff")))
    now = int(time.time())
    tasks_added = 0
    recs_added = 0

    with get_conn(db_path) as conn:
        insp_cache: dict[tuple[str, str], int] = {}
        for row in reader:
            lb = (row.get("标签") or "").strip()
            if not lb:
                continue
            date_s = (row.get("日期") or "").strip()
            epoch = 0
            if date_s and date_s != "--":
                try:
                    dt = datetime.strptime(date_s, "%Y-%m-%d").replace(hour=10, tzinfo=TZ_CN)
                    epoch = int(dt.timestamp())
                except ValueError:
                    epoch = 0

            ts = int(float(row.get("T+秒") or 0))
            dur_s = (row.get("时长") or "30s").strip()
            wins = 586 if "10" in dur_s else (58 if "1m" in dur_s else 29)

            def fval(k: str) -> float | None:
                v = (row.get(k) or "").strip()
                if not v or v == "--":
                    return None
                try:
                    return float(v)
                except ValueError:
                    return None

            v_text = (row.get("判定") or "").strip()
            verdict = NAME_TO_VERDICT.get(v_text, 0)

            room = ""
            pc = 0
            insp_id = None
            m = LABEL_PT_RE.match(lb)
            if m:
                room = m.group(1)
                pc = CODE_TO_PT.get(m.group(2).upper(), 0)
                ensure_room(conn, room, is_demo=0)
                cache_key = (room, date_s or "unknown")
                if cache_key not in insp_cache:
                    dedup_t = f"csv_task:{room}:{date_s or 'unknown'}"
                    ex = conn.execute("SELECT id FROM inspections WHERE dedup_key=?", (dedup_t,)).fetchone()
                    if ex:
                        insp_cache[cache_key] = int(ex["id"])
                    else:
                        c = conn.execute(
                            """
                            INSERT INTO inspections(dedup_key, device_task_id, room_code, scene, inspector, status, epoch, is_demo, created_at)
                            VALUES(?, 0, ?, 'CSV导入', '', 1, ?, 0, ?)
                            """,
                            (dedup_t, room, epoch, now),
                        )
                        insp_cache[cache_key] = int(c.lastrowid)
                        tasks_added += 1
                insp_id = insp_cache[cache_key]

            svm = fval("SVM均值")
            svm_max = fval("SVM峰值")
            va_f = fval("光照ADC")
            dedup_r = f"csv_rec:{lb}:{date_s}:{ts}:{round(fval('Pst均值') or 0.0, 3)}"
            c = conn.execute(
                """
                INSERT OR IGNORE INTO measurements(
                    dedup_key, insp_id, room_code, label, point_code, epoch, ts, windows,
                    m_mean, m_max, fi, pst, pst_max, svm, svm_max, vavg, freq, verdict, is_demo
                ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 0)
                """,
                (
                    dedup_r,
                    insp_id,
                    room,
                    lb,
                    pc,
                    epoch,
                    ts,
                    wins,
                    fval("m均值%") or 0.0,
                    fval("m峰值%") or 0.0,
                    fval("FlickerIndex") or 0.0,
                    fval("Pst均值") or 0.0,
                    fval("Pst峰值") or 0.0,
                    svm,
                    svm_max,
                    int(round(va_f)) if va_f is not None else None,
                    fval("主频Hz") or 0.0,
                    verdict,
                ),
            )
            if c.rowcount > 0:
                recs_added += 1

    return {"tasks_added": tasks_added, "records_added": recs_added}


def rename_room(old_room: str, new_room: str, db_path: Path = DB_PATH) -> dict[str, Any]:
    """将 OLED 自动编号 (如 Z001) 重命名/绑定到真实教室号 (如 A302)。"""
    old_c = old_room.strip()
    new_c = new_room.strip()
    if not old_c or not new_c or old_c == new_c:
        raise ValueError("教室号无效或未变化")

    with get_conn(db_path) as conn:
        ensure_room(conn, new_c, is_demo=0)
        conn.execute("UPDATE inspections SET room_code = ? WHERE room_code = ?", (new_c, old_c))
        rows = conn.execute("SELECT id, label, point_code FROM measurements WHERE room_code = ?", (old_c,)).fetchall()
        for r in rows:
            pc = int(r["point_code"] or 0)
            new_lbl = f"{new_c}-{PT_CODES[pc]}" if pc in PT_CODES else r["label"].replace(old_c, new_c, 1)
            conn.execute(
                "UPDATE measurements SET room_code = ?, label = ? WHERE id = ?",
                (new_c, new_lbl, int(r["id"])),
            )
        conn.execute("DELETE FROM rooms WHERE room_code = ?", (old_c,))
    return {"old_room": old_c, "new_room": new_c, "updated_records": len(rows)}


def seed_demo_data(db_path: Path = DB_PATH) -> dict[str, int]:
    """生成一套完整、贴合教学楼物理规律的演示数据集 (独立标记 is_demo=1, 一键可清空)。"""
    clear_demo_data(db_path)
    rng = random.Random(20261130)
    now_dt = datetime.now(tz=TZ_CN).replace(hour=10, minute=0, second=0, microsecond=0)
    now_ts = int(now_dt.timestamp())

    # 规划 A 栋 (5层×6室 = 30 间) + B 栋 (4层×5室 = 20 间)
    layout = [("A", 5, 6), ("B", 4, 5)]

    # 设定典型教室画像，用于答辩完整演示各种风险形态 + 整改闭环 + 衰减预测
    profiles: dict[str, dict[str, Any]] = {
        "A302": {"mode": "c_fail", "weeks": 6, "decay": "pst_fast"},     # 中心点 Pst 快速恶化 → C 整体风险
        "A204": {"mode": "b_local", "weeks": 6, "decay": "svm_fast"},    # RF 角点 SVM 逼近/超标 → B 局部风险
        "A101": {"mode": "light_decay", "weeks": 6, "decay": "light"},   # 光衰先兆，频闪尚合规
        "A403": {"mode": "fixed", "weeks": 2, "decay": "none"},          # 整改前后对比样板间 (C -> A)
        "A201": {"mode": "rising_soon", "weeks": 6, "decay": "pst_med"}, # 尚合规，预计 ~3 周后越限
        "A505": {"mode": "dark_corner", "weeks": 1, "decay": "none"},    # 角落过暗 → B 局部风险
        "B203": {"mode": "c_fail", "weeks": 5, "decay": "svm_fast"},     # B 栋 C 整体风险
        "B302": {"mode": "rising_soon", "weeks": 5, "decay": "svm_med"}, # B 栋预计 4 周越限
    }

    insp_cnt = 0
    meas_cnt = 0

    with get_conn(db_path) as conn:
        for bld, floors, cols in layout:
            for fl in range(1, floors + 1):
                for col in range(1, cols + 1):
                    room = f"{bld}{fl}{col:02d}"
                    ensure_room(conn, room, is_demo=1)

                    # 留出少量“未巡检”教室，体现真实普查覆盖率 (约 82%)
                    if (bld == "A" and fl == 5 and col in (2, 6)) or (bld == "B" and fl == 4 and col in (4, 5)):
                        continue

                    prof = profiles.get(room, {"mode": "pass", "weeks": 1, "decay": "none"})
                    n_weeks = prof["weeks"]
                    for w_idx in range(n_weeks):
                        days_ago = (n_weeks - 1 - w_idx) * 7
                        ep = int((now_dt - timedelta(days=days_ago)).timestamp())
                        scene = "夜间自习" if (fl % 2 == 0) else "白天上课"
                        dedup_t = f"demo_task:{room}:{w_idx}"
                        c = conn.execute(
                            """
                            INSERT INTO inspections(dedup_key, device_task_id, room_code, scene, inspector, status, epoch, is_demo, created_at)
                            VALUES(?, ?, ?, ?, '演示巡检员', 1, ?, 1, ?)
                            """,
                            (dedup_t, 900 + insp_cnt, room, scene, ep, now_ts),
                        )
                        insp_id = int(c.lastrowid)
                        insp_cnt += 1

                        for pt in range(1, 6):
                            pst = round(rng.uniform(0.06, 0.22), 3)
                            svm = round(rng.uniform(0.03, 0.14), 3)
                            vavg = int(rng.uniform(1680, 2250))
                            freq = 100.0
                            m_mean = round(rng.uniform(1.2, 4.5), 2)

                            mode = prof["mode"]
                            if mode == "c_fail" and pt in (1, 2, 3):
                                pst = round(0.45 + w_idx * 0.16 + rng.uniform(-0.02, 0.03), 3)
                                svm = round(0.22 + w_idx * 0.05 + rng.uniform(-0.01, 0.02), 3)
                                vavg = int(2050 - w_idx * 35 + rng.uniform(-15, 15))
                                freq = 50.0 if pt == 1 else 100.0
                                m_mean = round(18.0 + w_idx * 6.0, 2)
                            elif mode == "b_local" and pt == 3:
                                pst = round(0.25 + w_idx * 0.04, 3)
                                svm = round(0.18 + w_idx * 0.055 + rng.uniform(-0.01, 0.01), 3)
                                vavg = int(1950 - w_idx * 28)
                                freq = 200.0
                                m_mean = round(25.0 + w_idx * 4.0, 2)
                            elif mode == "rising_soon" and pt == 1:
                                if prof["decay"] == "pst_med":
                                    pst = round(0.32 + w_idx * 0.105 + rng.uniform(-0.015, 0.015), 3)
                                    vavg = int(2100 - w_idx * 32)
                                else:
                                    svm = round(0.12 + w_idx * 0.045 + rng.uniform(-0.008, 0.008), 3)
                                    vavg = int(2000 - w_idx * 30)
                                m_mean = round(12.0 + w_idx * 3.0, 2)
                            elif mode == "light_decay" and pt == 4:
                                vavg = int(2150 - w_idx * 52 + rng.uniform(-10, 10))
                                pst = round(0.18 + w_idx * 0.02, 3)
                            elif mode == "dark_corner" and pt == 5:
                                vavg = 320
                            elif mode == "fixed":
                                if w_idx == 0 and pt in (1, 3):
                                    pst = 1.65
                                    svm = 0.62
                                    vavg = 1520
                                    m_mean = 42.5
                                else:
                                    pst = round(rng.uniform(0.05, 0.12), 3)
                                    svm = round(rng.uniform(0.02, 0.07), 3)
                                    vavg = int(rng.uniform(1950, 2200))

                            if vavg < 400:
                                verdict = 6
                            elif vavg > 3000:
                                verdict = 7
                            elif pst > 1.0 and svm > 0.4:
                                verdict = 3
                            elif pst > 1.0:
                                verdict = 2
                            elif svm > 0.4:
                                verdict = 5
                            else:
                                verdict = 0

                            lbl = f"{room}-{PT_CODES[pt]}"
                            dedup_r = f"demo_rec:{room}:{w_idx}:{pt}"
                            conn.execute(
                                """
                                INSERT INTO measurements(
                                    dedup_key, insp_id, room_code, label, point_code, epoch, ts, windows,
                                    m_mean, m_max, fi, pst, pst_max, svm, svm_max, vavg, freq, verdict, is_demo
                                ) VALUES (?, ?, ?, ?, ?, ?, ?, 29, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 1)
                                """,
                                (
                                    dedup_r,
                                    insp_id,
                                    room,
                                    lbl,
                                    pt,
                                    ep,
                                    w_idx * 300 + pt * 35,
                                    m_mean,
                                    round(m_mean * 1.15, 2),
                                    round(min(0.5, m_mean / 220.0), 3),
                                    pst,
                                    round(pst * 1.12, 3),
                                    svm,
                                    round(svm * 1.1, 3),
                                    vavg,
                                    freq,
                                    verdict,
                                ),
                            )
                            meas_cnt += 1

    return {"inspections": insp_cnt, "measurements": meas_cnt}


def clear_demo_data(db_path: Path = DB_PATH) -> dict[str, int]:
    with get_conn(db_path) as conn:
        c1 = conn.execute("DELETE FROM measurements WHERE is_demo = 1").rowcount
        c2 = conn.execute("DELETE FROM inspections WHERE is_demo = 1").rowcount
        c3 = conn.execute("DELETE FROM rooms WHERE is_demo = 1").rowcount
    return {"measurements": c1, "inspections": c2, "rooms": c3}


def query_overview(dataset: str = "all", db_path: Path = DB_PATH) -> dict[str, Any]:
    """聚合全校教学楼热力图、KPI 卡片与灯具衰减预测榜。"""
    where_sql = ""
    if dataset == "real":
        where_sql = "WHERE is_demo = 0"
    elif dataset == "demo":
        where_sql = "WHERE is_demo = 1"

    with get_conn(db_path) as conn:
        rooms = [dict(r) for r in conn.execute(f"SELECT * FROM rooms {where_sql} ORDER BY building, floor, col_idx")]
        inspections = [
            dict(r)
            for r in conn.execute(
                f"SELECT * FROM inspections {where_sql} ORDER BY epoch ASC, id ASC"
            )
        ]
        measurements = [
            dict(r)
            for r in conn.execute(
                f"SELECT * FROM measurements {where_sql} ORDER BY epoch ASC, id ASC"
            )
        ]
        demo_count = int(conn.execute("SELECT COUNT(*) FROM inspections WHERE is_demo = 1").fetchone()[0])
        real_count = int(conn.execute("SELECT COUNT(*) FROM inspections WHERE is_demo = 0").fetchone()[0])

    # 将测量记录按 insp_id 归组
    meas_by_insp: dict[int, dict[int, dict[str, Any]]] = {}
    for m in measurements:
        iid = m.get("insp_id")
        pc = int(m.get("point_code") or 0)
        if iid and 1 <= pc <= 5:
            meas_by_insp.setdefault(int(iid), {})[pc] = m

    # 为每个巡检任务计算教室级汇总
    insp_by_room: dict[str, list[dict[str, Any]]] = {}
    for ins in inspections:
        pts = meas_by_insp.get(int(ins["id"]), {})
        sm = summarize_inspection(pts)
        ins_detail = {
            **ins,
            "summary": sm,
            "points": {str(k): v for k, v in pts.items()},
        }
        insp_by_room.setdefault(ins["room_code"], []).append(ins_detail)

    # 组织楼栋热力图结构
    buildings_map: dict[str, dict[str, Any]] = {}
    total_rooms = 0
    inspected_rooms = 0
    grade_counts = {"A": 0, "B": 0, "C": 0, "NONE": 0, "UNINSPECTED": 0}
    oled_unbound: list[str] = []

    for rm in rooms:
        code = rm["room_code"]
        bld = rm["building"]
        fl = int(rm["floor"])
        col = int(rm["col_idx"])
        total_rooms += 1
        if re.match(r"^Z\d+$", code, re.IGNORECASE):
            oled_unbound.append(code)

        hist = insp_by_room.get(code, [])
        latest = hist[-1] if hist else None
        prev = hist[-2] if len(hist) >= 2 else None
        if latest:
            inspected_rooms += 1
            g = latest["summary"]["grade"]
            grade_counts[g] = grade_counts.get(g, 0) + 1
        else:
            grade_counts["UNINSPECTED"] += 1

        b = buildings_map.setdefault(
            bld,
            {"name": bld, "max_floor": fl, "max_col": col, "rooms": []},
        )
        b["max_floor"] = max(b["max_floor"], fl)
        b["max_col"] = max(b["max_col"], col)
        b["rooms"].append(
            {
                "room_code": code,
                "building": bld,
                "floor": fl,
                "col_idx": col,
                "is_demo": int(rm["is_demo"]),
                "history_count": len(hist),
                "latest": latest,
                "prev": prev,
            }
        )

    from analytics import VERDICT_NAMES, analyze_lamp_decay, fmt_date

    decay_list = analyze_lamp_decay(measurements)
    urgent_4w = sum(
        1
        for d in decay_list
        if d["risk_level"] == "danger" or (d["ttf_weeks"] is not None and d["ttf_weeks"] <= 4.0)
    )
    light_decay_cnt = sum(1 for d in decay_list if d["light_decay"])

    # 普通测量模式独立灯具测点 (非 5 点巡检归属, 用于 15~25 盏台灯调光/多元灯具横向对比)
    standalone_lamps: list[dict[str, Any]] = []
    for m in measurements:
        if m.get("insp_id") or int(m.get("point_code") or 0) != 0:
            continue
        pst = float(m.get("pst") or 0.0)
        svm = float(m["svm"]) if m.get("svm") is not None else None
        verdict = int(m.get("verdict") or 0)
        ratio = max(pst / 1.0, (svm or 0.0) / 0.4)
        standalone_lamps.append(
            {
                "id": int(m["id"]),
                "label": m["label"],
                "date": fmt_date(m.get("epoch")),
                "epoch": int(m.get("epoch") or 0),
                "windows": int(m.get("windows") or 29),
                "freq": round(float(m.get("freq") or 0.0), 1),
                "m_mean": round(float(m.get("m_mean") or 0.0), 2),
                "m_max": round(float(m.get("m_max") or 0.0), 2),
                "fi": round(float(m.get("fi") or 0.0), 3),
                "pst": round(pst, 3),
                "svm": round(svm, 3) if svm is not None else None,
                "vavg": m.get("vavg"),
                "verdict": verdict,
                "verdict_text": VERDICT_NAMES.get(verdict, "--"),
                "risk_ratio": round(ratio, 3),
            }
        )
    standalone_lamps.sort(
        key=lambda x: (0 if x["verdict"] not in (0, 4) else 1, -x["risk_ratio"], -x["id"])
    )

    pass_rate = round(100.0 * grade_counts["A"] / inspected_rooms, 1) if inspected_rooms else 0.0

    return {
        "dataset": dataset,
        "has_demo": demo_count > 0,
        "has_real": real_count > 0,
        "kpi": {
            "total_rooms": total_rooms,
            "inspected_rooms": inspected_rooms,
            "pass_rate": pass_rate,
            "grade_a": grade_counts["A"],
            "grade_b": grade_counts["B"],
            "grade_c": grade_counts["C"],
            "urgent_4w": urgent_4w,
            "light_decay_cnt": light_decay_cnt,
            "standalone_cnt": len(standalone_lamps),
            "total_records": len(measurements),
        },
        "oled_unbound": oled_unbound,
        "buildings": list(buildings_map.values()),
        "decay_ranking": decay_list,
        "standalone_lamps": standalone_lamps,
    }
