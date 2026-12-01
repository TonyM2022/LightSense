"""LightSense 校园光健康分析引擎：教室级汇总、整改对比与 Theil-Sen 灯具衰减预测。"""

from __future__ import annotations

import math
from datetime import datetime, timedelta, timezone
from typing import Any

TZ_CN = timezone(timedelta(hours=8))

PT_CODES = {1: "C", 2: "LF", 3: "RF", 4: "LB", 5: "RB"}
PT_NAMES = {1: "中心", 2: "左前", 3: "右前", 4: "左后", 5: "右后"}
CODE_TO_PT = {v: k for k, v in PT_CODES.items()}

VERDICT_NAMES = {
    0: "合规 PASS",
    1: "超标 · 波动深度",
    2: "超标 · Pst^LM",
    3: "超标 · 双项",
    4: "高频豁免",
    5: "超标 · SVM",
    6: "光线过暗",
    7: "光线太亮",
}

NAME_TO_VERDICT = {v: k for k, v in VERDICT_NAMES.items()}

# 趋势噪声与限值配置 (与设备端 webdash.cpp TRM 保持一致)
TREND_META = {
    "pst": {"name": "Pst^LM", "limit": 1.0, "noise": 0.03},
    "svm": {"name": "SVM", "limit": 0.4, "noise": 0.015},
    "vavg": {"name": "光照均值", "limit": None, "noise": 25.0},
}


def verdict_severity(v: int) -> int:
    if v in (0, 4):
        return 0
    if v == 3:
        return 3
    if v in (6, 7):
        return 1
    return 2


def fmt_date(epoch: int | None) -> str:
    if not epoch or epoch <= 0:
        return "--"
    return datetime.fromtimestamp(epoch, tz=TZ_CN).strftime("%Y-%m-%d")


def summarize_inspection(points: dict[int, dict[str, Any]]) -> dict[str, Any]:
    """按设备端 classroomSummarize() 同口径汇总 5 点结果。"""
    pts_cnt = len(points)
    pass_cnt = 0
    fail_cnt = 0
    dark_cnt = 0
    bright_cnt = 0
    pst_fail_cnt = 0
    svm_fail_cnt = 0
    m_high = False
    center_fail = False
    worst_pt = 0
    worst_sev = 0

    max_pst = 0.0
    max_svm = 0.0
    vavg_vals: list[float] = []

    for pt in range(1, 6):
        r = points.get(pt)
        if not r:
            continue
        pst = float(r.get("pst") or 0.0)
        svm = float(r.get("svm") or 0.0) if r.get("svm") is not None else 0.0
        m_mean = float(r.get("m_mean") or 0.0)
        va = r.get("vavg")
        v = int(r.get("verdict") or 0)

        max_pst = max(max_pst, pst)
        max_svm = max(max_svm, svm)
        if va is not None and va > 0:
            vavg_vals.append(float(va))

        if pst > 1.0:
            pst_fail_cnt += 1
        if svm > 0.4:
            svm_fail_cnt += 1
        if m_mean >= 30.0 and pst <= 1.0 and svm <= 0.4:
            m_high = True

        if v in (0, 4):
            pass_cnt += 1
            continue

        fail_cnt += 1
        if v == 6:
            dark_cnt += 1
        elif v == 7:
            bright_cnt += 1
        if pt == 1:
            center_fail = True
        sev = verdict_severity(v)
        if sev > worst_sev:
            worst_sev = sev
            worst_pt = pt

    if pts_cnt < 5:
        grade = "NONE"
        grade_text = f"未测全 ({pts_cnt}/5)"
    elif fail_cnt == 0:
        grade = "A"
        grade_text = "A 教室合规"
    elif fail_cnt <= 2 and not center_fail:
        grade = "B"
        grade_text = "B 局部风险"
    else:
        grade = "C"
        grade_text = "C 整体风险"

    advice: list[dict[str, str]] = []
    if grade == "A":
        advice.append({"level": "ok", "text": "5 点均合规 (Pst^LM ≤ 1, SVM ≤ 0.4, 光照正常)，建议按周期定期复测。"})
    if pst_fail_cnt:
        advice.append({"level": "danger", "text": "Pst^LM 超标 (低频闪)：建议更换高频/无频闪 LED 驱动，核实是否使用可控硅调光。"})
    if svm_fail_cnt:
        advice.append({"level": "danger", "text": "SVM 超标：与驱动电源纹波及调光方式强相关，建议排查驱动器纹波抑制、避免低成本 PWM 调光。"})
    if dark_cnt:
        advice.append({"level": "warn", "text": f"有 {dark_cnt} 处点位光照偏暗：建议核实灯具功率、老化光衰或遮挡情况。"})
    if bright_cnt:
        advice.append({"level": "warn", "text": f"有 {bright_cnt} 处点位光照偏亮：建议避开直射或复核测点高度。"})
    if m_high:
        advice.append({"level": "warn", "text": "部分点位波动深度较大但 Pst/SVM 合规：属高频调制，建议核查同批驱动器一致性。"})
    if fail_cnt >= 3:
        advice.append({"level": "danger", "text": "多数点位同时异常：优先排查同一供电回路或总驱动电源，而非逐灯更换。"})
    elif center_fail and fail_cnt <= 2:
        advice.append({"level": "warn", "text": "中心点异常而四角正常：多为单灯具或对应驱动故障，建议优先检查中心灯具。"})
    elif 0 < fail_cnt <= 2 and not center_fail:
        advice.append({"level": "warn", "text": "局部角点异常：建议针对异常点位对应灯具整改后复测。"})
    if pts_cnt < 5:
        advice.append({"level": "warn", "text": f"尚有 {5 - pts_cnt} 个点位未测，暂不下合规结论。"})

    avg_vavg = round(sum(vavg_vals) / len(vavg_vals), 1) if vavg_vals else 0.0

    # 综合健康分 (0~100, 便于热力图呈现“虽合规但逼近限值”的渐变)
    risk_ratio = max(max_pst / 1.0, max_svm / 0.4)
    if dark_cnt or bright_cnt:
        risk_ratio = max(risk_ratio, 1.1)
    score = max(0, min(100, round(100.0 - min(risk_ratio, 2.0) * 45.0)))

    return {
        "points": pts_cnt,
        "pass_cnt": pass_cnt,
        "fail_cnt": fail_cnt,
        "dark_cnt": dark_cnt,
        "bright_cnt": bright_cnt,
        "pst_fail_cnt": pst_fail_cnt,
        "svm_fail_cnt": svm_fail_cnt,
        "worst_pt": worst_pt,
        "worst_code": PT_CODES.get(worst_pt, "--"),
        "worst_name": PT_NAMES.get(worst_pt, "--"),
        "grade": grade,
        "grade_text": grade_text,
        "max_pst": round(max_pst, 3),
        "max_svm": round(max_svm, 3),
        "avg_vavg": avg_vavg,
        "score": score,
        "advice": advice,
    }


def _median(vals: list[float]) -> float:
    if not vals:
        return 0.0
    s = sorted(vals)
    n = len(s)
    mid = n // 2
    if n % 2 == 1:
        return s[mid]
    return 0.5 * (s[mid - 1] + s[mid])


def theil_sen_fit(xs: list[float], ys: list[float]) -> dict[str, Any]:
    """Theil-Sen 稳健线性回归 (x 为距首测天数, y 为指标值)。"""
    n = len(xs)
    span = xs[-1] - xs[0] if n >= 2 else 0.0
    if n < 3 or span <= 0.0:
        return {"ok": False, "n": n, "span": span, "a": 0.0, "b": 0.0, "per_week": 0.0, "r2": 0.0}

    slopes: list[float] = []
    for i in range(n):
        for j in range(i + 1, n):
            dx = xs[j] - xs[i]
            if dx > 0.0:
                slopes.append((ys[j] - ys[i]) / dx)
    b = _median(slopes)
    a = _median([ys[i] - b * xs[i] for i in range(n)])

    y_mean = sum(ys) / n
    ss_res = sum((ys[i] - (a + b * xs[i])) ** 2 for i in range(n))
    ss_tot = sum((ys[i] - y_mean) ** 2 for i in range(n))
    r2 = (1.0 - ss_res / ss_tot) if ss_tot > 1e-12 else 1.0
    if not math.isfinite(r2):
        r2 = 0.0

    return {
        "ok": True,
        "n": n,
        "span": round(span, 1),
        "a": a,
        "b": b,
        "per_week": b * 7.0,
        "r2": round(max(-1.0, min(1.0, r2)), 3),
    }


def analyze_lamp_decay(records: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """对全校所有带真实日期的灯具做 Theil-Sen 衰减回归与越限预测，按风险紧急度排序。"""
    groups: dict[str, list[dict[str, Any]]] = {}
    for r in records:
        epoch = int(r.get("epoch") or 0)
        if epoch <= 0:
            continue
        key = r["label"]
        groups.setdefault(key, []).append(r)

    results: list[dict[str, Any]] = []
    for label, rows in groups.items():
        rows.sort(key=lambda x: int(x["epoch"]))
        if len(rows) < 3:
            continue
        t0 = int(rows[0]["epoch"])
        xs = [(int(r["epoch"]) - t0) / 86400.0 for r in rows]
        if xs[-1] <= 0.0:
            continue

        pst_ys = [float(r["pst"]) for r in rows]
        svm_ys = [float(r["svm"]) if r.get("svm") is not None else 0.0 for r in rows]
        va_pairs = [(xs[i], float(r["vavg"])) for i, r in enumerate(rows) if r.get("vavg") is not None and r["vavg"] > 0]

        f_pst = theil_sen_fit(xs, pst_ys)
        f_svm = theil_sen_fit(xs, svm_ys)
        f_va = (
            theil_sen_fit([p[0] for p in va_pairs], [p[1] for p in va_pairs])
            if len(va_pairs) >= 3
            else {"ok": False, "per_week": 0.0, "a": 0.0, "b": 0.0, "r2": 0.0}
        )

        last = rows[-1]
        last_epoch = int(last["epoch"])
        last_pst = pst_ys[-1]
        last_svm = svm_ys[-1]
        last_verdict = int(last.get("verdict") or 0)

        def calc_ttf(fit: dict[str, Any], cur_val: float, limit: float, noise: float) -> float | None:
            if not fit["ok"] or fit["per_week"] < noise:
                return None
            if cur_val >= limit:
                return 0.0
            days = (limit - cur_val) / fit["b"]
            return round(max(0.1, days / 7.0), 1)

        ttf_pst = calc_ttf(f_pst, last_pst, 1.0, TREND_META["pst"]["noise"])
        ttf_svm = calc_ttf(f_svm, last_svm, 0.4, TREND_META["svm"]["noise"])

        # 取最紧迫的主导恶化指标
        primary_metric = "pst"
        ttf_weeks: float | None = None
        if ttf_pst is not None and ttf_svm is not None:
            if ttf_svm < ttf_pst:
                primary_metric, ttf_weeks = "svm", ttf_svm
            else:
                primary_metric, ttf_weeks = "pst", ttf_pst
        elif ttf_pst is not None:
            primary_metric, ttf_weeks = "pst", ttf_pst
        elif ttf_svm is not None:
            primary_metric, ttf_weeks = "svm", ttf_svm
        elif last_svm / 0.4 > last_pst / 1.0:
            primary_metric = "svm"

        light_decay = bool(f_va["ok"] and f_va["per_week"] <= -TREND_META["vavg"]["noise"])

        # 风险等级与排序权重
        pred_date: str | None = None
        if last_verdict not in (0, 4) or last_pst > 1.0 or last_svm > 0.4:
            risk_level = "danger"
            risk_tag = "已超标"
            sort_key = (0, 0.0)
            pred_date = fmt_date(last_epoch)
        elif ttf_weeks is not None and ttf_weeks <= 4.0:
            risk_level = "danger"
            risk_tag = f"预计 {ttf_weeks:.1f} 周越限"
            sort_key = (1, ttf_weeks)
            pred_date = fmt_date(last_epoch + int(ttf_weeks * 7 * 86400))
        elif ttf_weeks is not None and ttf_weeks <= 12.0:
            risk_level = "warn"
            risk_tag = f"预计 {ttf_weeks:.1f} 周越限"
            sort_key = (2, ttf_weeks)
            pred_date = fmt_date(last_epoch + int(ttf_weeks * 7 * 86400))
        elif light_decay:
            risk_level = "warn"
            risk_tag = f"光衰先兆 {f_va['per_week']:.0f} ADC/周"
            sort_key = (3, f_va["per_week"])
        elif ttf_weeks is not None:
            risk_level = "info"
            risk_tag = f"缓慢上升 ({ttf_weeks:.0f} 周)"
            sort_key = (4, ttf_weeks)
        else:
            risk_level = "ok"
            risk_tag = "稳定"
            sort_key = (5, 999.0)

        series = [
            {
                "date": fmt_date(int(r["epoch"])),
                "epoch": int(r["epoch"]),
                "day": round(xs[i], 2),
                "pst": round(pst_ys[i], 3),
                "svm": round(svm_ys[i], 3),
                "vavg": r.get("vavg"),
                "verdict": int(r.get("verdict") or 0),
            }
            for i, r in enumerate(rows)
        ]

        results.append(
            {
                "label": label,
                "room_code": last.get("room_code") or "",
                "point_code": int(last.get("point_code") or 0),
                "point_name": PT_NAMES.get(int(last.get("point_code") or 0), "--"),
                "samples": len(rows),
                "span_days": round(xs[-1], 1),
                "last_date": fmt_date(last_epoch),
                "last_pst": round(last_pst, 3),
                "last_svm": round(last_svm, 3),
                "last_vavg": last.get("vavg"),
                "last_verdict": last_verdict,
                "primary_metric": primary_metric,
                "pst_fit": {
                    "ok": f_pst["ok"],
                    "a": round(f_pst["a"], 5),
                    "b": round(f_pst["b"], 5),
                    "per_week": round(f_pst["per_week"], 4),
                    "r2": f_pst["r2"],
                },
                "svm_fit": {
                    "ok": f_svm["ok"],
                    "a": round(f_svm["a"], 5),
                    "b": round(f_svm["b"], 5),
                    "per_week": round(f_svm["per_week"], 4),
                    "r2": f_svm["r2"],
                },
                "vavg_fit": {
                    "ok": f_va["ok"],
                    "a": round(f_va["a"], 3),
                    "b": round(f_va["b"], 3),
                    "per_week": round(f_va["per_week"], 1),
                    "r2": f_va["r2"],
                },
                "ttf_weeks": ttf_weeks,
                "pred_date": pred_date,
                "light_decay": light_decay,
                "risk_level": risk_level,
                "risk_tag": risk_tag,
                "series": series,
                "_sort": sort_key,
            }
        )

    results.sort(key=lambda x: x["_sort"])
    for item in results:
        item.pop("_sort", None)
    return results
