const $ = (id) => document.getElementById(id);

let toastTimer;
function toast(msg) {
  const el = $("toast");
  el.textContent = msg;
  el.classList.add("show");
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => el.classList.remove("show"), 2600);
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

async function load() {
  try {
    const d = await api("api/status");
    const cfg = d.config || {};
    const bindings = d.bindings || [];
    const hosts = d.hosts || [];
    $("stBound").textContent = bindings.length + " 台";
    $("stOnline").textContent = hosts.length + " 台";
    $("stAuto").textContent = cfg.auto_bind ? `开启 (${cfg.interval_seconds}s)` : "已关闭";
    $("stLast").textContent = (d.last_sync && d.last_sync.timestamp) ? d.last_sync.timestamp.slice(11) : "尚未运行";

    $("cfgAuto").checked = !!cfg.auto_bind;
    $("cfgInterval").value = cfg.interval_seconds || 180;
    $("cfgMax").value = cfg.max_entries || 100;
    $("cfgLease").value = cfg.lease_time || 604800;

    const tbOnline = $("tbOnline");
    tbOnline.innerHTML = hosts.length ? hosts.map(h => `
      <tr>
        <td>${h.hostname || "<span class='muted'>未知</span>"}</td>
        <td><code>${h.ip}</code></td>
        <td><code>${h.mac}</code></td>
        <td>${h.phy_port || "-"}</td>
        <td>${h.bound ? '<span class="badge ok">已固定</span>' : '<span class="badge wait">未固定</span>'}</td>
        <td>${h.bound ? "-" : `<button class="btn sm primary" onclick="quickBind(this, '${h.hostname || ""}', '${h.mac}', '${h.ip}')">立即固定</button>`}</td>
      </tr>`).join("") : '<tr><td colspan="6" class="muted">暂无在线设备</td></tr>';

    const tbBound = $("tbBound");
    tbBound.innerHTML = bindings.length ? bindings.map((b, i) => `
      <tr>
        <td>${i + 1}</td>
        <td>${b.alias || "-"}</td>
        <td><code>${b.ip}</code></td>
        <td><code>${b.mac}</code></td>
        <td><button class="btn danger" onclick="delBind(this, ${b.row_no})">解绑</button></td>
      </tr>`).join("") : '<tr><td colspan="5" class="muted">暂无静态绑定</td></tr>';
  } catch (e) {
    toast("加载失败: " + e.message);
  }
}

window.quickBind = (btn, alias, mac, ip) => withBtnLoading(btn, "绑定中...", async () => {
  try {
    await api("api/bind", { alias, mac, ip });
    toast("已固定 " + ip);
    await load();
  } catch (e) { toast(e.message); }
});

window.delBind = (btn, rowNo) => {
  if (!confirm("确定解除这条静态 IP 绑定吗？")) return;
  return withBtnLoading(btn, "解绑中...", async () => {
    try {
      await api("api/delete", { row_no: rowNo });
      toast("已解除绑定");
      await load();
    } catch (e) { toast(e.message); }
  });
};

$("btnRefresh").onclick = () => withBtnLoading($("btnRefresh"), "刷新中...", async () => {
  await load();
  toast("已刷新最新列表");
});

$("btnSync").onclick = () => withBtnLoading($("btnSync"), "同步中...", async () => {
  try {
    const r = await api("api/sync", {});
    toast(`同步完成：新增 ${r.result.added_count} 台，共固定 ${r.result.total_bound} 台`);
    await load();
  } catch (e) { toast(e.message); }
});

$("btnSaveCfg").onclick = () => withBtnLoading($("btnSaveCfg"), "保存中...", async () => {
  try {
    await api("api/config", {
      auto_bind: $("cfgAuto").checked,
      interval_seconds: parseInt($("cfgInterval").value, 10) || 180,
      max_entries: parseInt($("cfgMax").value, 10) || 100,
      lease_time: parseInt($("cfgLease").value, 10) || 604800,
    });
    toast("策略已保存并生效");
    await load();
  } catch (e) { toast(e.message); }
});

$("btnAdd").onclick = () => {
  const alias = $("addAlias").value.trim();
  const mac = $("addMac").value.trim();
  const ip = $("addIp").value.trim();
  if (!mac || !ip) return toast("请填写 MAC 和 IP");
  return withBtnLoading($("btnAdd"), "添加中...", async () => {
    try {
      await api("api/bind", { alias, mac, ip });
      $("addAlias").value = ""; $("addMac").value = ""; $("addIp").value = "";
      toast("添加成功");
      await load();
    } catch (e) { toast(e.message); }
  });
};

load();
