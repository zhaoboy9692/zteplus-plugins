const $ = (id) => document.getElementById(id);

let toastTimer;
function toast(msg) {
  const el = $("toast");
  el.textContent = msg;
  el.classList.add("show");
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => el.classList.remove("show"), 3000);
}

async function withBtnLoading(btn, loadingText, fn) {
  if (!btn) return fn();
  const orig = btn.textContent;
  btn.disabled = true;
  btn.classList.add("loading");
  if (loadingText) btn.textContent = loadingText;
  try {
    return await fn();
  } finally {
    btn.classList.remove("loading");
    btn.textContent = orig;
    btn.disabled = false;
  }
}

async function api(path, body) {
  const opt = body !== undefined
    ? { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify(body) }
    : { method: "GET" };
  const res = await fetch(path, opt);
  const data = await res.json();
  if (!res.ok) throw new Error(data.error || "请求失败");
  return data;
}

function toggleModeUI() {
  const m = $("cfgMode").value;
  $("wrapDaily").style.display = m === "daily" ? "" : "none";
  $("wrapInterval").style.display = m === "interval" ? "" : "none";
}

async function load(probe = false) {
  if (probe) {
    $("stPub").textContent = "查询中...";
    $("cardPub").classList.add("pulsing");
  }
  try {
    const d = await api("api/status" + (probe ? "?probe=1" : ""));
    const c = d.config || {};
    $("stPPP").textContent = d.ppp_ip || "未检测到 ppp0";
    if (probe) $("stPub").textContent = d.public_ip || "探测失败（点此重试）";
    $("stNow").textContent = (d.router_now || "").slice(11) || "-";
    $("stSched").textContent = c.schedule_enabled
      ? (c.schedule_mode === "daily" ? `每天 ${c.daily_time}` : `每 ${c.interval_hours} 小时`)
      : "已关闭";

    const box = $("prereqBox");
    const tag = $("prereqStatus");
    if (d.pppoe_ready) {
      box.classList.remove("warn");
      tag.className = "prereq-tag ok";
      tag.textContent = "✓ 当前已满足 PPPoE 条件";
      if (!$("btnRedial").classList.contains("loading")) $("btnRedial").disabled = !!d.redialing;
    } else {
      box.classList.add("warn");
      tag.className = "prereq-tag err";
      tag.textContent = "✗ 未检测到 PPPoE 拨号（请先改光猫桥接）";
      $("btnRedial").disabled = true;
    }

    $("cfgEnabled").checked = !!c.schedule_enabled;
    $("cfgMode").value = c.schedule_mode || "daily";
    $("cfgDaily").value = c.daily_time || "04:00";
    $("cfgInterval").value = c.interval_hours || 12;
    $("cfgWait").value = c.wait_seconds || 5;
    $("cfgProbe").checked = c.probe_public_ip !== false;
    toggleModeUI();

    const list = d.history || [];
    $("tbHist").innerHTML = list.length ? list.map(r => `
      <tr>
        <td>${r.timestamp}</td>
        <td>${r.trigger === "schedule" ? "定时" : "手动"}</td>
        <td><code>${r.old_ppp || "-"}</code></td>
        <td><code>${r.new_ppp || "-"}</code></td>
        <td><code>${r.new_public || "-"}</code></td>
        <td><span class="badge ${r.success ? "ok" : "err"}">${r.message}</span></td>
      </tr>`).join("") : '<tr><td colspan="6" class="muted">暂无重拨记录</td></tr>';
  } catch (e) {
    toast("加载失败: " + e.message);
  } finally {
    if (probe) $("cardPub").classList.remove("pulsing");
  }
}

$("cfgMode").onchange = toggleModeUI;

$("btnProbe").onclick = () => withBtnLoading($("btnProbe"), "探测中...", async () => {
  await load(true);
  toast("已刷新状态与外网出口 IP");
});

$("cardPub").onclick = async () => {
  await load(true);
  toast("外网出口 IP 已刷新");
};

$("btnSave").onclick = () => withBtnLoading($("btnSave"), "保存中...", async () => {
  try {
    await api("api/config", {
      schedule_enabled: $("cfgEnabled").checked,
      schedule_mode: $("cfgMode").value,
      daily_time: $("cfgDaily").value || "04:00",
      interval_hours: parseInt($("cfgInterval").value, 10) || 12,
      wait_seconds: parseInt($("cfgWait").value, 10) || 5,
      probe_public_ip: $("cfgProbe").checked,
    });
    toast("定时策略已保存");
    await load(false);
  } catch (e) { toast(e.message); }
});

$("btnRedial").onclick = () => {
  if (!confirm("重拨会导致断网约 5~10 秒，确定立即重拨换 IP 吗？")) return;
  return withBtnLoading($("btnRedial"), "正在重拨中...", async () => {
    try {
      const r = await api("api/redial", { wait_seconds: parseInt($("cfgWait").value, 10) || 5 });
      toast(r.record.message);
      await load(true);
    } catch (e) { toast(e.message); }
  });
};

$("btnClear").onclick = () => withBtnLoading($("btnClear"), "清空中...", async () => {
  try {
    await api("api/clear-history", {});
    toast("记录已清空");
    await load(false);
  } catch (e) { toast(e.message); }
});

load(false).then(() => load(true));
