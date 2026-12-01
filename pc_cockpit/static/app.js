const $ = id => document.getElementById(id);

const VNAME = {
  0: "合规 PASS", 1: "超标·波动深度", 2: "超标·Pst^LM", 3: "超标·双项",
  4: "高频豁免", 5: "超标·SVM", 6: "光线过暗", 7: "光线太亮"
};
const PT_INFO = [
  { pt: 2, code: "LF", name: "左前", col: 1, row: 1 },
  { pt: 3, code: "RF", name: "右前", col: 3, row: 1 },
  { pt: 1, code: "C",  name: "中心", col: 2, row: 2 },
  { pt: 4, code: "LB", name: "左后", col: 1, row: 3 },
  { pt: 5, code: "RB", name: "右后", col: 3, row: 3 }
];

let state = null;
let curBuilding = "";
let curLampLabel = "";
let curModalRoom = null;

function esc(s) {
  return String(s ?? "").replace(/[&<>"]/g, c => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" }[c]));
}

function showToast(msg, isErr = false) {
  const el = $("toast");
  el.textContent = msg;
  el.className = "toast" + (isErr ? " err" : "");
  el.style.display = "";
  clearTimeout(showToast._t);
  showToast._t = setTimeout(() => { el.style.display = "none"; }, 4200);
}

async function api(url, opt) {
  const r = await fetch(url, opt);
  const j = await r.json().catch(() => ({}));
  if (!r.ok) throw new Error(j.err || `HTTP ${r.status}`);
  return j;
}

async function loadOverview() {
  const ds = $("datasetSel").value;
  try {
    state = await api("/api/overview?dataset=" + encodeURIComponent(ds));
    renderAll();
  } catch (e) {
    showToast("加载数据失败: " + e.message, true);
  }
}

async function syncDevice() {
  const host = $("devHost").value.trim() || "192.168.4.1";
  const btn = $("btnSync");
  btn.disabled = true;
  btn.textContent = "同步中...";
  try {
    const res = await api("/api/sync", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ host })
    });
    showToast(`同步成功 (${res.host})：新增 ${res.tasks_added} 次巡检、${res.records_added} 条测点记录`);
    await loadOverview();
  } catch (e) {
    showToast(e.message, true);
  } finally {
    btn.disabled = false;
    btn.textContent = "一键同步设备";
  }
}

async function importCsvFiles(files) {
  if (!files || !files.length) return;
  let tAdd = 0, rAdd = 0;
  try {
    for (const f of files) {
      const txt = await f.text();
      const res = await api("/api/import/csv", {
        method: "POST",
        headers: { "Content-Type": "text/csv; charset=utf-8" },
        body: txt
      });
      tAdd += res.tasks_added || 0;
      rAdd += res.records_added || 0;
    }
    showToast(`CSV 导入完成：新增 ${tAdd} 次巡检、${rAdd} 条记录`);
    await loadOverview();
  } catch (e) {
    showToast("CSV 导入失败: " + e.message, true);
  } finally {
    $("csvInput").value = "";
  }
}

async function toggleDemo() {
  const hasDemo = state && state.has_demo;
  try {
    if (hasDemo) {
      if (!confirm("确定清空所有模拟演示数据？（实测数据会保留）")) return;
      await api("/api/demo/clear", { method: "POST" });
      showToast("已清空演示数据");
    } else {
      const res = await api("/api/demo/seed", { method: "POST" });
      showToast(`已生成教学楼演示数据（${res.inspections} 次巡检 / ${res.measurements} 条记录）`);
    }
    await loadOverview();
  } catch (e) {
    showToast(e.message, true);
  }
}

async function renameRoomFlow(oldCode) {
  const newCode = prompt(`将离线教室号「${oldCode}」绑定为真实教室号（例如 A302 / B105）：`, oldCode);
  if (!newCode || !newCode.trim() || newCode.trim() === oldCode) return;
  try {
    const res = await api("/api/room/rename", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ old_room: oldCode, new_room: newCode.trim() })
    });
    showToast(`已将 ${res.old_room} 绑定为 ${res.new_room}（更新 ${res.updated_records} 条记录）`);
    closeModal();
    await loadOverview();
  } catch (e) {
    showToast("重命名失败: " + e.message, true);
  }
}

function toggleBig() {
  const on = document.body.classList.toggle("big");
  $("btnBig").classList.toggle("on", on);
  try { localStorage.setItem("lsCockpitBig", on ? "1" : "0"); } catch (_) {}
  drawTrendChart();
}

function renderAll() {
  if (!state) return;
  const k = state.kpi;
  $("demoPill").style.display = state.has_demo ? "" : "none";
  $("btnDemo").textContent = state.has_demo ? "清空演示数据" : "加载演示数据";
  $("btnDemo").classList.toggle("on", !!state.has_demo);

  // KPI
  const covPct = k.total_rooms ? Math.round(100 * k.inspected_rooms / k.total_rooms) : 0;
  $("kpiCov").textContent = `${k.inspected_rooms} / ${k.total_rooms} 间`;
  $("kpiCovBar").style.width = covPct + "%";
  $("kpiCovSub").textContent = `覆盖率 ${covPct}% · 累计 ${k.total_records} 条测点记录`;
  $("kpiPass").textContent = k.inspected_rooms ? `${k.pass_rate}%` : "--";
  $("kpiGrades").textContent = `A合规 ${k.grade_a} · B局部 ${k.grade_b} · C整体 ${k.grade_c}`;
  $("kpiRisk").textContent = `${k.grade_b + k.grade_c} 间`;
  $("kpiRiskSub").textContent = `C 整体风险 ${k.grade_c} 间 · B 局部风险 ${k.grade_b} 间`;
  $("kpiUrgent").textContent = `${k.urgent_4w} 盏`;
  $("kpiDecaySub").textContent = `光衰先兆灯具 ${k.light_decay_cnt} 盏`;

  // OLED 未绑定提示条
  const unbound = state.oled_unbound || [];
  $("oledBanner").style.display = unbound.length ? "" : "none";
  $("oledChips").innerHTML = unbound
    .map(c => `<button class="oled-chip" onclick="renameRoomFlow('${esc(c)}')">${esc(c)} → 绑定教室号</button>`)
    .join("");

  // 楼栋页签
  const blds = state.buildings || [];
  if (!blds.some(b => b.name === curBuilding)) {
    curBuilding = blds.length ? blds[0].name : "";
  }
  $("bldTabs").innerHTML = blds
    .map(b => `<button class="${b.name === curBuilding ? "act" : ""}" onclick="pickBuilding('${esc(b.name)}')">${esc(b.name)}</button>`)
    .join("");

  renderHeatmap();
  renderStandaloneLamps();
  renderRanking();
}

function renderStandaloneLamps() {
  const all = (state && state.standalone_lamps) || [];
  const flt = $("lampFilter") ? $("lampFilter").value : "all";
  const rows = all.filter(r => {
    if (flt === "fail") return r.verdict !== 0 && r.verdict !== 4;
    if (flt === "pass") return r.verdict === 0 || r.verdict === 4;
    return true;
  });
  if ($("lampCnt")) $("lampCnt").textContent = `${all.length} 条`;
  const wrap = $("lampsWrap");
  if (!wrap) return;
  if (!rows.length) {
    wrap.innerHTML = `<div class="empty-tip">暂无独立灯具对比记录。在设备网页「普通测量」打标签测量多盏台灯或校内灯具后，点击「一键同步设备」或「导入 CSV」即可对比。</div>`;
    return;
  }
  let html = `<table class="tbl"><tr><th>灯具 / 档位标签</th><th>日期</th><th>主频</th><th>m%</th><th>Pst^LM (≤1)</th><th>SVM (≤0.4)</th><th>光照</th><th>判定</th></tr>`;
  for (const r of rows) {
    const ok = r.verdict === 0 || r.verdict === 4;
    const pstCls = r.pst > 1.0 ? "text-danger" : (r.pst > 0.7 ? "text-warn" : "");
    const svmCls = (r.svm != null && r.svm > 0.4) ? "text-danger" : ((r.svm != null && r.svm > 0.28) ? "text-warn" : "");
    const barW = Math.min(100, Math.round((r.risk_ratio || 0) * 50));
    const barClr = ok ? "#22c55e" : "#ef4444";
    html += `<tr>
      <td><b>${esc(r.label)}</b><div class="bar-mini"><div class="bar-fill" style="width:${barW}%;background:${barClr}"></div></div></td>
      <td>${esc(r.date)}</td>
      <td>${Number(r.freq).toFixed(1)} Hz</td>
      <td>${Number(r.m_mean).toFixed(1)}%</td>
      <td class="${pstCls}">${Number(r.pst).toFixed(3)}</td>
      <td class="${svmCls}">${r.svm != null ? Number(r.svm).toFixed(3) : "--"}</td>
      <td>${r.vavg != null ? r.vavg : "--"}</td>
      <td class="${ok ? "text-ok" : "text-danger"}" style="font-weight:700">${esc(r.verdict_text)}</td>
    </tr>`;
  }
  html += `</table>`;
  wrap.innerHTML = html;
}

function pickBuilding(name) {
  curBuilding = name;
  renderAll();
}

function cellStyle(room, metric) {
  const latest = room.latest;
  if (!latest) {
    return { bg: "rgba(51,65,85,.28)", bd: "#334155", txt: "#94a3b8", val: "未巡检", sub: "点击无记录" };
  }
  const sm = latest.summary;
  if (metric === "grade") {
    if (sm.grade === "A") return { bg: "rgba(34,197,94,.20)", bd: "#22c55e", txt: "#86efac", val: "A 合规", sub: `Pst ${sm.max_pst} · SVM ${sm.max_svm}` };
    if (sm.grade === "B") return { bg: "rgba(245,158,11,.22)", bd: "#f59e0b", txt: "#fcd34d", val: "B 局部风险", sub: `最差 ${sm.worst_code} · ${sm.fail_cnt}/5异常` };
    if (sm.grade === "C") return { bg: "rgba(239,68,68,.26)", bd: "#ef4444", txt: "#fca5a5", val: "C 整体风险", sub: `最差 ${sm.worst_code} · ${sm.fail_cnt}/5异常` };
    return { bg: "rgba(100,116,139,.22)", bd: "#64748b", txt: "#cbd5e1", val: `未测全 ${sm.points}/5`, sub: `异常 ${sm.fail_cnt}` };
  }
  if (metric === "pst") {
    const v = sm.max_pst;
    const c = v > 1.0 ? ["#ef4444", "rgba(239,68,68,.28)", "#fca5a5"]
      : v > 0.7 ? ["#f59e0b", "rgba(245,158,11,.22)", "#fcd34d"]
      : ["#22c55e", "rgba(34,197,94,.18)", "#86efac"];
    return { bd: c[0], bg: c[1], txt: c[2], val: `Pst ${v.toFixed(2)}`, sub: v > 1.0 ? "超标 (>1.0)" : (v > 0.7 ? "逼近限值" : "安全裕度足") };
  }
  if (metric === "svm") {
    const v = sm.max_svm;
    const c = v > 0.4 ? ["#ef4444", "rgba(239,68,68,.28)", "#fca5a5"]
      : v > 0.28 ? ["#f59e0b", "rgba(245,158,11,.22)", "#fcd34d"]
      : ["#22c55e", "rgba(34,197,94,.18)", "#86efac"];
    return { bd: c[0], bg: c[1], txt: c[2], val: `SVM ${v.toFixed(2)}`, sub: v > 0.4 ? "超标 (>0.4)" : (v > 0.28 ? "逼近限值" : "安全裕度足") };
  }
  // light
  const va = sm.avg_vavg || 0;
  const c = (va < 400 || va > 3000) ? ["#ef4444", "rgba(239,68,68,.25)", "#fca5a5"]
    : va < 1100 ? ["#f59e0b", "rgba(245,158,11,.22)", "#fcd34d"]
    : ["#38bdf8", "rgba(56,189,248,.18)", "#bae6fd"];
  return { bd: c[0], bg: c[1], txt: c[2], val: `ADC ${Math.round(va)}`, sub: va < 400 ? "过暗" : (va > 3000 ? "过亮" : "量程正常") };
}

function renderHeatmap() {
  const wrap = $("heatmapWrap");
  const leg = $("heatLegend");
  const metric = $("heatMetric").value;
  const blds = (state && state.buildings) || [];
  const bld = blds.find(b => b.name === curBuilding);

  if (!bld || !bld.rooms.length) {
    wrap.innerHTML = `<div class="empty-tip">暂无教室数据。请点击右上角「一键同步设备」、「导入 CSV」，或点击「加载演示数据」体验完整热力图。</div>`;
    leg.innerHTML = "";
    return;
  }

  const grid = {};
  for (const rm of bld.rooms) {
    grid[`${rm.floor}:${rm.col_idx}`] = rm;
  }

  let html = "";
  for (let fl = bld.max_floor; fl >= 1; fl--) {
    let cells = "";
    for (let col = 1; col <= bld.max_col; col++) {
      const rm = grid[`${fl}:${col}`];
      if (!rm) {
        cells += `<div class="room-cell empty"></div>`;
        continue;
      }
      const st = cellStyle(rm, metric);
      const improved = rm.prev && rm.latest && rm.prev.summary.grade !== "A" && rm.latest.summary.grade === "A";
      const tag = improved ? `<span class="rc-tag" style="color:#86efac">已整改</span>`
        : (rm.history_count >= 2 ? `<span class="rc-tag">${rm.history_count}次</span>` : "");
      cells += `
        <div class="room-cell" style="background:${st.bg};border-color:${st.bd};color:${st.txt}"
             onclick="openRoomModal('${esc(rm.room_code)}')">
          ${tag}
          <div class="rc-code">${esc(rm.room_code)}</div>
          <div class="rc-val">${esc(st.val)}</div>
          <div class="rc-sub">${esc(st.sub)}</div>
        </div>`;
    }
    html += `
      <div class="floor-row">
        <div class="floor-lbl">${fl}F</div>
        <div class="floor-cells" style="grid-template-columns:repeat(${bld.max_col},minmax(0,1fr))">${cells}</div>
      </div>`;
  }
  wrap.innerHTML = html;

  if (metric === "grade") {
    leg.innerHTML = `
      <span class="leg-item"><i class="leg-sw" style="background:#22c55e"></i>A 教室合规</span>
      <span class="leg-item"><i class="leg-sw" style="background:#f59e0b"></i>B 局部风险 (1~2角点异常)</span>
      <span class="leg-item"><i class="leg-sw" style="background:#ef4444"></i>C 整体风险 (≥3点或中心异常)</span>
      <span class="leg-item"><i class="leg-sw" style="background:#334155"></i>未巡检</span>`;
  } else if (metric === "pst") {
    leg.innerHTML = `
      <span class="leg-item"><i class="leg-sw" style="background:#22c55e"></i>≤ 0.7 安全</span>
      <span class="leg-item"><i class="leg-sw" style="background:#f59e0b"></i>0.7 ~ 1.0 逼近限值</span>
      <span class="leg-item"><i class="leg-sw" style="background:#ef4444"></i>&gt; 1.0 超标</span>`;
  } else if (metric === "svm") {
    leg.innerHTML = `
      <span class="leg-item"><i class="leg-sw" style="background:#22c55e"></i>≤ 0.28 安全</span>
      <span class="leg-item"><i class="leg-sw" style="background:#f59e0b"></i>0.28 ~ 0.40 逼近限值</span>
      <span class="leg-item"><i class="leg-sw" style="background:#ef4444"></i>&gt; 0.40 超标</span>`;
  } else {
    leg.innerHTML = `
      <span class="leg-item"><i class="leg-sw" style="background:#38bdf8"></i>1100 ~ 3000 良好</span>
      <span class="leg-item"><i class="leg-sw" style="background:#f59e0b"></i>400 ~ 1100 偏暗</span>
      <span class="leg-item"><i class="leg-sw" style="background:#ef4444"></i>&lt;400 过暗 / &gt;3000 过亮</span>`;
  }
}

function renderRanking() {
  const list = (state && state.decay_ranking) || [];
  $("rankCount").textContent = `${list.length} 盏可追踪`;
  const box = $("rankList");

  if (!list.length) {
    box.innerHTML = `<div class="empty-tip">暂无满足趋势回归条件的灯具（同一灯具需 ≥3 次带真实日期的复测记录）。</div>`;
    curLampLabel = "";
    drawTrendChart();
    return;
  }

  if (!list.some(x => x.label === curLampLabel)) {
    curLampLabel = list[0].label;
    $("trendMetric").value = list[0].primary_metric || "pst";
  }

  box.innerHTML = list.slice(0, 12).map((item, idx) => `
    <div class="rank-item ${item.label === curLampLabel ? "act" : ""}" onclick="pickLamp('${esc(item.label)}')">
      <div class="rk-no">#${idx + 1}</div>
      <div>
        <div class="rk-title">${esc(item.label)} <span style="color:var(--dim);font-weight:400">(${esc(item.point_name)})</span></div>
        <div class="rk-meta">Pst ${item.last_pst.toFixed(2)} · SVM ${item.last_svm.toFixed(2)} · 跨度 ${item.span_days}天 (${item.samples}次)</div>
      </div>
      <span class="rk-pill rk-${item.risk_level}">${esc(item.risk_tag)}</span>
    </div>`).join("");

  drawTrendChart();
}

function pickLamp(label) {
  curLampLabel = label;
  const item = (state.decay_ranking || []).find(x => x.label === label);
  if (item && item.primary_metric) $("trendMetric").value = item.primary_metric;
  renderRanking();
}

function drawTrendChart() {
  const cv = $("trendCanvas");
  const dpr = window.devicePixelRatio || 1;
  const w = cv.clientWidth || 420;
  const h = cv.clientHeight || 220;
  cv.width = Math.round(w * dpr);
  cv.height = Math.round(h * dpr);
  const ctx = cv.getContext("2d");
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  ctx.clearRect(0, 0, w, h);

  const item = (state && state.decay_ranking || []).find(x => x.label === curLampLabel);
  if (!item) {
    $("chartTitle").textContent = "灯具衰减双轴预测";
    $("chartSub").textContent = "暂无可预测灯具";
    $("trendAlerts").innerHTML = "";
    ctx.fillStyle = "#64748b";
    ctx.font = "13px sans-serif";
    ctx.fillText("暂无趋势数据", w / 2 - 42, h / 2);
    return;
  }

  const met = $("trendMetric").value;
  const isPst = met === "pst";
  const lim = isPst ? 1.0 : 0.4;
  const fit = isPst ? item.pst_fit : item.svm_fit;
  const pts = item.series;

  $("chartTitle").textContent = `${item.label} 双轴衰减预测`;
  $("chartSub").textContent = `左轴 ${isPst ? "Pst^LM" : "SVM"} (${fit.per_week >= 0 ? "+" : ""}${fit.per_week.toFixed(3)}/周, R²=${fit.r2}) · 右轴 光照 ADC (${item.vavg_fit.per_week >= 0 ? "+" : ""}${item.vavg_fit.per_week.toFixed(0)}/周)`;

  const L = 44, R = 48, T = 18, B = 28;
  const gw = w - L - R, gh = h - T - B;

  // 外推天数：若存在上升斜率且预计 12 周内越限，则画到越限点；否则向外延展 14 天
  const spanDays = Math.max(1, item.span_days);
  let extraDays = 14;
  if (fit.ok && fit.b > 0) {
    const lastVal = isPst ? item.last_pst : item.last_svm;
    if (lastVal < lim) {
      const toLim = (lim - lastVal) / fit.b;
      extraDays = Math.min(84, Math.max(14, toLim * 1.12));
    }
  }
  const xMax = spanDays + extraDays;
  const ys = pts.map(p => isPst ? p.pst : p.svm);
  let yMax = Math.max(lim * 1.18, ...ys);
  if (fit.ok) yMax = Math.max(yMax, fit.a + fit.b * xMax);
  const yMin = 0;

  const vas = pts.map(p => p.vavg).filter(v => v != null && v > 0);
  const vaMin = vas.length ? Math.max(0, Math.min(...vas) - 180) : 0;
  const vaMax = vas.length ? Math.max(...vas) + 180 : 3000;

  const X = d => L + gw * (d / xMax);
  const Y = v => T + gh * (1 - (v - yMin) / Math.max(1e-6, yMax - yMin));
  const Yva = v => T + gh * (1 - (v - vaMin) / Math.max(1, vaMax - vaMin));

  // 网格 & 坐标轴
  ctx.font = "10px monospace";
  ctx.strokeStyle = "#1e293b";
  ctx.lineWidth = 1;
  for (let i = 0; i <= 4; i++) {
    const v = yMin + (yMax - yMin) * i / 4;
    const yy = Math.round(Y(v)) + 0.5;
    ctx.beginPath(); ctx.moveTo(L, yy); ctx.lineTo(w - R, yy); ctx.stroke();
    ctx.fillStyle = "#94a3b8";
    ctx.fillText(v.toFixed(2), 4, yy + 3);
    const vv = vaMin + (vaMax - vaMin) * i / 4;
    ctx.fillStyle = "#f59e0b";
    ctx.fillText(Math.round(vv), w - R + 5, yy + 3);
  }

  // X 轴首/末/外推日期
  ctx.fillStyle = "#94a3b8";
  ctx.fillText(pts[0].date.slice(5), L, h - 8);
  ctx.fillText(pts[pts.length - 1].date.slice(5), X(spanDays) - 16, h - 8);
  ctx.fillStyle = "#f59e0b";
  ctx.fillText(`+${Math.round(extraDays / 7)}周预测`, w - R - 46, h - 8);

  // 红色限值线
  const yLim = Math.round(Y(lim)) + 0.5;
  ctx.strokeStyle = "#ef4444";
  ctx.setLineDash([5, 4]);
  ctx.beginPath(); ctx.moveTo(L, yLim); ctx.lineTo(w - R, yLim); ctx.stroke();
  ctx.setLineDash([]);
  ctx.fillStyle = "#ef4444";
  ctx.fillText(`限值 ${lim}`, L + 4, yLim - 4);

  // 右轴：光照均值虚线
  if (vas.length >= 2) {
    ctx.strokeStyle = "rgba(245,158,11,.78)";
    ctx.setLineDash([3, 3]);
    ctx.lineWidth = 1.5;
    ctx.beginPath();
    let started = false;
    pts.forEach(p => {
      if (p.vavg == null || p.vavg <= 0) return;
      const px = X(p.day), py = Yva(p.vavg);
      if (!started) { ctx.moveTo(px, py); started = true; } else ctx.lineTo(px, py);
    });
    ctx.stroke();
    ctx.setLineDash([]);
  }

  // 左轴：实测折线
  ctx.strokeStyle = "#38bdf8";
  ctx.lineWidth = 2;
  ctx.beginPath();
  pts.forEach((p, i) => {
    const px = X(p.day), py = Y(isPst ? p.pst : p.svm);
    i ? ctx.lineTo(px, py) : ctx.moveTo(px, py);
  });
  ctx.stroke();

  // Theil-Sen 拟合 + 预测外推虚线
  if (fit.ok) {
    ctx.strokeStyle = "#f97316";
    ctx.lineWidth = 1.6;
    ctx.setLineDash([6, 4]);
    ctx.beginPath();
    ctx.moveTo(X(0), Y(fit.a));
    ctx.lineTo(X(xMax), Y(fit.a + fit.b * xMax));
    ctx.stroke();
    ctx.setLineDash([]);

    // 若外推线在可视范围内穿过限值线，标出预测越限交点
    if (fit.b > 0) {
      const crossDay = (lim - fit.a) / fit.b;
      if (crossDay >= spanDays && crossDay <= xMax) {
        const cx = X(crossDay), cy = Y(lim);
        ctx.beginPath(); ctx.arc(cx, cy, 4.5, 0, Math.PI * 2);
        ctx.fillStyle = "#ef4444"; ctx.fill();
        ctx.strokeStyle = "#fff"; ctx.lineWidth = 1.5; ctx.stroke();
      }
    }
  }

  // 实测数据点
  pts.forEach(p => {
    const px = X(p.day), py = Y(isPst ? p.pst : p.svm);
    ctx.beginPath(); ctx.arc(px, py, 3.8, 0, Math.PI * 2);
    ctx.fillStyle = (p.verdict === 0 || p.verdict === 4) ? "#22c55e" : "#ef4444";
    ctx.fill();
  });

  // 底部预警文案
  const alerts = [];
  if (item.risk_level === "danger" && item.pred_date) {
    alerts.push({ cls: "danger", txt: `${item.label}：${item.risk_tag}（参考日期 ${item.pred_date}），建议安排检修或更换无频闪驱动。` });
  } else if (item.ttf_weeks != null) {
    alerts.push({ cls: "warn", txt: `${item.label} 指标呈上升趋势，预计 ${item.ttf_weeks} 周后 (${item.pred_date || "--"}) 越过限值。` });
  }
  if (item.light_decay) {
    alerts.push({ cls: "warn", txt: `光衰先兆：光照均值以 ${item.vavg_fit.per_week.toFixed(0)} ADC/周 下降，建议清洁灯罩或排查灯管老化。` });
  }
  if (!alerts.length) {
    alerts.push({ cls: "ok", txt: `近 ${item.samples} 次测量（跨度 ${item.span_days} 天）指标平稳，未见显著衰减。` });
  }
  $("trendAlerts").innerHTML = alerts.map(a => `<div class="t-alert ${a.cls}">${esc(a.txt)}</div>`).join("");
}

function openRoomModal(roomCode) {
  let rm = null;
  for (const b of (state.buildings || [])) {
    const found = b.rooms.find(x => x.room_code === roomCode);
    if (found) { rm = found; break; }
  }
  if (!rm || !rm.latest) return;
  curModalRoom = rm;

  const lat = rm.latest;
  const sm = lat.summary;
  $("mTitle").textContent = `${rm.room_code} 教室巡检详情`;
  $("mMeta").textContent = `楼栋 ${rm.building} ${rm.floor}F · 场景: ${lat.scene || "--"} · 巡检人: ${lat.inspector || "--"} · 累计 ${rm.history_count} 次巡检`;

  // 5 点平面图
  $("mFloorplan").innerHTML = PT_INFO.map(p => {
    const r = lat.points[String(p.pt)];
    if (!r) {
      return `<div class="fp-pt" style="grid-column:${p.col};grid-row:${p.row}"><b>${p.code} ${p.name}</b>未测</div>`;
    }
    const ok = r.verdict === 0 || r.verdict === 4;
    return `
      <div class="fp-pt ${ok ? "ok" : "fail"}" style="grid-column:${p.col};grid-row:${p.row}">
        <b>${p.code} ${p.name}</b>
        Pst ${Number(r.pst).toFixed(2)} · SVM ${r.svm != null ? Number(r.svm).toFixed(2) : "--"}<br>
        ADC ${r.vavg ?? "--"} · ${esc(VNAME[r.verdict] || "--")}
      </div>`;
  }).join("");

  const gCls = sm.grade === "A" ? "text-ok" : (sm.grade === "B" ? "text-warn" : "text-danger");
  $("mGrade").className = "grade-big " + gCls;
  $("mGrade").textContent = sm.grade_text;
  $("mStats").textContent = `异常点位: ${sm.fail_cnt}/${sm.points} · 最差点位: ${sm.worst_code} ${sm.worst_name} · Pst 峰值 ${sm.max_pst} · SVM 峰值 ${sm.max_svm} · 平均光照 ${sm.avg_vavg}`;
  $("mAdvice").innerHTML = (sm.advice || []).map(a => `<div class="t-alert ${a.level}">${esc(a.text)}</div>`).join("");

  // 整改前后对比
  const cmpWrap = $("mCompareWrap");
  if (rm.prev) {
    cmpWrap.style.display = "";
    let rows = `<tr><th>点位</th><th>Pst (前→后)</th><th>SVM (前→后)</th><th>光照 (前→后)</th><th>变化结论</th></tr>`;
    for (const p of PT_INFO) {
      const a = rm.prev.points[String(p.pt)];
      const b = lat.points[String(p.pt)];
      if (!a || !b) continue;
      const dp = b.pst - a.pst, ds = (b.svm || 0) - (a.svm || 0);
      let txt = "基本持平", cls = "";
      if (a.verdict !== 0 && b.verdict === 0) { txt = "整改有效 (异常→合规)"; cls = "text-ok"; }
      else if (a.verdict === 0 && b.verdict !== 0) { txt = "出现新异常"; cls = "text-danger"; }
      else if (dp > 0.03 || ds > 0.015) { txt = "指标恶化"; cls = "text-danger"; }
      else if (dp < -0.03 || ds < -0.015) { txt = "指标改善"; cls = "text-ok"; }
      rows += `<tr>
        <td>${p.code} ${p.name}</td>
        <td>${Number(a.pst).toFixed(3)} → ${Number(b.pst).toFixed(3)}</td>
        <td>${a.svm != null ? Number(a.svm).toFixed(3) : "--"} → ${b.svm != null ? Number(b.svm).toFixed(3) : "--"}</td>
        <td>${a.vavg ?? "--"} → ${b.vavg ?? "--"}</td>
        <td class="${cls}" style="font-weight:700">${txt}</td>
      </tr>`;
    }
    $("mCompareTbl").innerHTML = rows;
  } else {
    cmpWrap.style.display = "none";
  }

  $("roomModal").style.display = "flex";
}

function promptRenameCurrent() {
  if (curModalRoom) renameRoomFlow(curModalRoom.room_code);
}

function closeModal() {
  $("roomModal").style.display = "none";
}

window.addEventListener("resize", () => drawTrendChart());

(function init() {
  try {
    if (localStorage.getItem("lsCockpitBig") === "1") {
      document.body.classList.add("big");
      $("btnBig").classList.add("on");
    }
  } catch (_) {}
  loadOverview();
})();
