const $ = (id) => document.getElementById(id);

const state = {
  config: null,
  health: null,
  games: null,
  stockSaves: [],
  direction: "stock_to_modded",
  selectedPairId: null,
  activeEventSource: null,
  activeJobId: null,
};

function fmtBytes(bytes) {
  if (!bytes) return "0 B";
  const units = ["B", "KB", "MB", "GB"];
  let idx = 0;
  let val = bytes;
  while (val >= 1024 && idx < units.length - 1) {
    val /= 1024;
    idx++;
  }
  return `${val.toFixed(idx ? 1 : 0)} ${units[idx]}`;
}

async function api(url, opts = {}) {
  const res = await fetch(url, {
    headers: { "Content-Type": "application/json", ...(opts.headers || {}) },
    ...opts,
  });
  const data = await res.json().catch(() => ({}));
  if (!res.ok) throw new Error(data.detail || data.error || `HTTP ${res.status}`);
  return data;
}

/* Tabs */
document.querySelectorAll(".tab").forEach((btn) => {
  btn.addEventListener("click", () => {
    document.querySelectorAll(".tab").forEach((b) => b.classList.remove("active"));
    document.querySelectorAll(".tab-panel").forEach((p) => p.classList.remove("active"));
    btn.classList.add("active");
    $(`tab-${btn.dataset.tab}`).classList.add("active");
    if (btn.dataset.tab === "backups") loadBackups();
  });
});

/* Direction */
function setDirection(dir) {
  state.direction = dir;
  $("dirStockToModded").classList.toggle("active", dir === "stock_to_modded");
  $("dirModdedToStock").classList.toggle("active", dir === "modded_to_stock");
  renderGamesPicker();
  updateSkipCheckboxVisibility();
  updateSummary();
}
$("dirStockToModded").onclick = () => setDirection("stock_to_modded");
$("dirModdedToStock").onclick = () => setDirection("modded_to_stock");

function currentTitles() {
  return {
    stock: $("stockTitleInput").value.trim().toUpperCase(),
    modded: $("moddedTitleInput").value.trim().toUpperCase(),
  };
}

function titleLabel(tid, list) {
  if (!tid) return "—";
  const found = (list || []).find((g) => g.title_id === tid);
  return found && found.name && found.name !== tid ? `${found.name} (${tid})` : tid;
}

function updateSkipCheckboxVisibility() {
  const row = $("skipStockBackupRow");
  const synced = state.health?.stock?.profile_synced;
  const { stock } = currentTitles();
  const hasCached = state.stockSaves.some((s) => s.title_id.toUpperCase() === stock);
  if (state.direction === "modded_to_stock" && synced && stock && !hasCached) {
    row.classList.remove("hidden");
  } else {
    row.classList.add("hidden");
    $("skipStockBackup").checked = false;
  }
}

function updateSummary() {
  const { stock, modded } = currentTitles();
  const stockUser = state.games?.stock_user
    ? `${state.games.stock_user.name} (${state.games.stock_user.id})`
    : state.config?.stock?.user_id_hex || "Auto-detect on connect";
  const moddedUser = state.games?.modded_user
    ? `${state.games.modded_user.name} (${state.games.modded_user.id})`
    : state.config?.modded?.user_id_hex || "Auto-detect";

  const stockLabel = titleLabel(stock, state.games?.stock_games);
  const moddedLabel = titleLabel(modded, state.games?.modded_games);
  const same = stock && modded && stock === modded;

  if (state.direction === "stock_to_modded") {
    $("flowSourceConsole").textContent = "Stock PS5";
    $("flowSourceUser").textContent = `User: ${stockUser}`;
    $("flowSourceGame").textContent = stockLabel;
    $("flowTargetConsole").textContent = "Modded PS5";
    $("flowTargetUser").textContent = `User: ${moddedUser}`;
    $("flowTargetGame").textContent = moddedLabel;
    $("flowBackupNote").textContent = "Existing Modded save is backed up before overwriting";
    $("btnStartTransfer").textContent =
      stock && modded
        ? `Transfer Stock (${stock}) → Overwrite Modded (${modded})`
        : "Pick a Game Above (or Use Connect & Pick Live)";
  } else {
    $("flowSourceConsole").textContent = "Modded PS5";
    $("flowSourceUser").textContent = `User: ${moddedUser}`;
    $("flowSourceGame").textContent = moddedLabel;
    $("flowTargetConsole").textContent = "Stock PS5";
    $("flowTargetUser").textContent = `User: ${stockUser}`;
    $("flowTargetGame").textContent = stockLabel;
    $("flowBackupNote").textContent = $("skipStockBackup").checked
      ? "Skipping Stock backup (unplayed game)"
      : "Existing Stock save is backed up before upload";
    $("btnStartTransfer").textContent =
      stock && modded
        ? `Transfer Modded (${modded}) → Overwrite Stock (${stock})`
        : "Pick a Game Above to Start Transfer";
  }

  $("btnStartTransfer").disabled = !(stock && modded);
  const badge = $("flowModeBadge");
  if (!stock || !modded) {
    badge.textContent = "Select a game";
  } else {
    badge.textContent = same ? "Same Region · Fast Resign" : "Cross-Region · Re-Region";
  }
  updateSkipCheckboxVisibility();
}

$("skipStockBackup").addEventListener("change", updateSummary);

$("stockTitleInput").addEventListener("input", () => {
  state.selectedPairId = null;
  renderPairLists();
  renderGamesPicker();
  updateSummary();
  loadSiblings($("stockTitleInput").value.trim().toUpperCase(), "modded");
});
$("moddedTitleInput").addEventListener("input", () => {
  state.selectedPairId = null;
  renderPairLists();
  renderGamesPicker();
  updateSummary();
  loadSiblings($("moddedTitleInput").value.trim().toUpperCase(), "stock");
});

async function loadSiblings(tid, fillTarget) {
  const box = $("siblingSuggestions");
  if (!/^PPSA\d{5}$/.test(tid)) {
    box.replaceChildren();
    return;
  }
  try {
    const data = await api(`/api/titles/${encodeURIComponent(tid)}/siblings`);
    const destGames =
      fillTarget === "modded" ? state.games?.modded_games || [] : state.games?.stock_games || [];
    const destSet = new Set(destGames.map((g) => g.title_id));
    const currentDest = fillTarget === "modded" ? currentTitles().modded : currentTitles().stock;

    box.replaceChildren();
    const candidates = [];
    if (tid) {
      candidates.push({
        title_id: tid,
        region: data.current?.region || "Same",
        name: `${data.current?.name || tid} (Same Title ID)`,
        installed: destSet.has(tid),
      });
    }
    for (const s of data.siblings || []) {
      candidates.push({ ...s, installed: destSet.has(s.title_id) });
    }
    candidates.sort((a, b) => Number(b.installed) - Number(a.installed));

    for (const s of candidates) {
      const btn = document.createElement("button");
      btn.type = "button";
      btn.className = `chip ${currentDest === s.title_id ? "selected" : ""}`;
      btn.textContent = `${s.region || "?"} · ${s.title_id} — ${s.name}${s.installed ? " [On Target]" : ""}`;
      btn.onclick = () => {
        if (fillTarget === "modded") $("moddedTitleInput").value = s.title_id;
        else $("stockTitleInput").value = s.title_id;
        renderGamesPicker();
        updateSummary();
        loadSiblings(tid, fillTarget);
      };
      box.appendChild(btn);
    }
  } catch {
    box.replaceChildren();
  }
}

let searchTimer = null;
$("titleSearchInput").addEventListener("input", () => {
  clearTimeout(searchTimer);
  const q = $("titleSearchInput").value.trim();
  if (!q) {
    $("titleSearchResults").replaceChildren();
    return;
  }
  searchTimer = setTimeout(async () => {
    try {
      const data = await api(`/api/titles/search?q=${encodeURIComponent(q)}&limit=12`);
      const box = $("titleSearchResults");
      box.replaceChildren();
      for (const r of data.results || []) {
        const btn = document.createElement("button");
        btn.type = "button";
        btn.className = "chip";
        btn.textContent = `${r.region || "?"} · ${r.title_id} — ${r.name}`;
        btn.onclick = () => {
          if (state.direction === "stock_to_modded") {
            $("stockTitleInput").value = r.title_id;
            if (!$("moddedTitleInput").value.trim()) $("moddedTitleInput").value = r.title_id;
            loadSiblings(r.title_id, "modded");
          } else {
            $("moddedTitleInput").value = r.title_id;
            if (!$("stockTitleInput").value.trim()) $("stockTitleInput").value = r.title_id;
            loadSiblings(r.title_id, "stock");
          }
          renderGamesPicker();
          updateSummary();
        };
        box.appendChild(btn);
      }
    } catch {
      $("titleSearchResults").replaceChildren();
    }
  }, 200);
});

function selectGamePairValues(stockTid, moddedTid) {
  $("stockTitleInput").value = stockTid;
  $("moddedTitleInput").value = moddedTid;
  renderPairLists();
  renderGamesPicker();
  updateSummary();
  if (state.direction === "stock_to_modded") loadSiblings(stockTid, "modded");
  else loadSiblings(moddedTid, "stock");
}

function selectPair(pair) {
  state.selectedPairId = pair.id;
  selectGamePairValues(pair.stock_title_id, pair.modded_title_id);
}

function renderGamesPicker() {
  const g = state.games;
  const { stock, modded } = currentTitles();
  const isS2M = state.direction === "stock_to_modded";

  $("btnLiveStockTransfer").classList.toggle("hidden", !isS2M);
  $("sourceGamesHeading").textContent = isS2M
    ? "Games on Stock PS5 (Source)"
    : "Games on Modded PS5 (Source)";
  $("targetGamesHeading").textContent = isS2M
    ? "Target Game on Modded PS5 (Destination)"
    : "Target Game on Stock PS5 (Destination)";

  const autoSection = $("autoMatchSection");
  const autoList = $("autoMatchList");
  autoList.replaceChildren();
  const matches = g?.auto_matches || [];
  if (matches.length) {
    autoSection.classList.remove("hidden");
    for (const m of matches) {
      const card = document.createElement("button");
      card.type = "button";
      const isSelected = stock === m.stock_title_id && modded === m.modded_title_id;
      card.className = `game-card ${isSelected ? "selected" : ""}`;
      const titleEl = document.createElement("div");
      titleEl.className = "title";
      titleEl.textContent = m.name;
      const metaEl = document.createElement("div");
      metaEl.className = "meta mono";
      metaEl.textContent = isS2M
        ? `${m.stock_title_id} → ${m.modded_title_id}`
        : `${m.modded_title_id} → ${m.stock_title_id}`;
      const tagEl = document.createElement("div");
      tagEl.className = "meta";
      tagEl.textContent = m.match_type === "same_region" ? "Same region on both PS5s" : "Cross-region pair detected";
      card.append(titleEl, metaEl, tagEl);
      card.onclick = () => selectGamePairValues(m.stock_title_id, m.modded_title_id);
      autoList.appendChild(card);
    }
  } else {
    autoSection.classList.add("hidden");
  }

  const srcList = $("sourceGameList");
  srcList.replaceChildren();
  const sourceItems = isS2M ? g?.stock_games || [] : g?.modded_games || [];
  const destItems = isS2M ? g?.modded_games || [] : g?.stock_games || [];
  const destTids = new Set(destItems.map((x) => x.title_id));

  if (!sourceItems.length) {
    const empty = document.createElement("div");
    empty.className = "muted";
    empty.textContent = isS2M
      ? "No cached Stock game list yet — click 'Connect to Stock PS5 & Pick Live (1 Session)' on the right."
      : "No saves found on Modded PS5 (check Modded PS5 IP & User in Settings).";
    srcList.appendChild(empty);
    return;
  }

  for (const item of sourceItems) {
    const card = document.createElement("button");
    card.type = "button";
    const activeTid = isS2M ? stock : modded;
    card.className = `game-card ${activeTid === item.title_id ? "selected" : ""}`;
    const titleEl = document.createElement("div");
    titleEl.className = "title";
    titleEl.textContent = item.name;
    const metaEl = document.createElement("div");
    metaEl.className = "meta";
    metaEl.textContent = `${item.region || "PS5"} · ${item.title_id}`;
    const sizeEl = document.createElement("div");
    sizeEl.className = "meta";
    sizeEl.textContent = isS2M ? fmtBytes(item.size) : `${item.save_count} save file(s)`;
    card.append(titleEl, metaEl, sizeEl);

    card.onclick = () => {
      const autoMatch = matches.find((m) =>
        isS2M ? m.stock_title_id === item.title_id : m.modded_title_id === item.title_id
      );
      if (autoMatch) {
        selectGamePairValues(autoMatch.stock_title_id, autoMatch.modded_title_id);
      } else if (isS2M) {
        const dest = destTids.has(item.title_id) ? item.title_id : item.title_id;
        selectGamePairValues(item.title_id, dest);
      } else {
        const dest = destTids.has(item.title_id) ? item.title_id : item.title_id;
        selectGamePairValues(dest, item.title_id);
      }
    };
    srcList.appendChild(card);
  }
}

function renderPairLists() {
  const pairs = state.config?.game_pairs || [];
  $("pairSection").classList.toggle("hidden", pairs.length === 0);
  $("pairList").replaceChildren();
  for (const p of pairs) {
    const row = document.createElement("div");
    row.className = `pair-item ${state.selectedPairId === p.id ? "selected" : ""}`;
    const strong = document.createElement("strong");
    strong.textContent = p.label;
    const span = document.createElement("span");
    span.className = "mono";
    span.textContent = `${p.stock_title_id} ↔ ${p.modded_title_id}`;
    row.append(strong, span);
    row.onclick = () => selectPair(p);
    $("pairList").appendChild(row);
  }

  $("settingsPairList").replaceChildren();
  for (const p of pairs) {
    const row = document.createElement("div");
    row.className = "pair-item";
    const left = document.createElement("div");
    const strong = document.createElement("strong");
    strong.textContent = p.label + " ";
    const span = document.createElement("span");
    span.className = "mono";
    span.textContent = `${p.stock_title_id} ↔ ${p.modded_title_id}`;
    left.append(strong, span);
    const delBtn = document.createElement("button");
    delBtn.className = "btn small danger";
    delBtn.type = "button";
    delBtn.textContent = "Remove";
    delBtn.onclick = async () => {
      await api(`/api/game-pairs/${encodeURIComponent(p.id)}`, { method: "DELETE" });
      await loadConfig();
    };
    row.append(left, delBtn);
    $("settingsPairList").appendChild(row);
  }
}

async function loadGamesOverview() {
  try {
    state.games = await api("/api/games");
    renderGamesPicker();
    updateSummary();
  } catch {}
}

async function loadConfig() {
  state.config = await api("/api/config");
  const c = state.config;
  $("cfgStockIp").value = c.stock.ip;
  $("cfgStockAid").value = c.stock.account_id_hex;
  $("cfgStockUid").value = c.stock.user_id_hex;
  $("cfgStockHw").value = c.stock.hardware_id;
  $("stockMetaInfo").textContent = c.stock.host_id || c.stock.firmware
    ? `Host ID: ${c.stock.host_id || "—"} · FW: ${c.stock.firmware || "—"}`
    : "";
  $("cfgModdedIp").value = c.modded.ip;
  $("cfgModdedAid").value = c.modded.account_id_hex;
  $("cfgModdedUid").value = c.modded.user_id_hex;
  $("cfgSavemgrPort").value = c.modded.savemgr_port;
  $("cfgLoaderPort").value = c.modded.loader_port;
  $("cfgKeepConfirmed").value = c.keep_last_confirmed;
  $("cfgDisplayName").value = c.upload_display_name;

  if (!state.selectedPairId && c.game_pairs.length && !$("stockTitleInput").value) {
    selectPair(c.game_pairs[0]);
  } else {
    renderPairLists();
    updateSummary();
  }
}

function renderStockUserPicker(users) {
  const box = $("stockUserPicker");
  box.replaceChildren();
  if (!users || !users.length) return;
  const currentUid = $("cfgStockUid").value.trim().toLowerCase();
  for (const u of users) {
    const chip = document.createElement("button");
    chip.type = "button";
    chip.className = `chip ${currentUid === String(u.id).toLowerCase() ? "selected" : ""}`;
    chip.textContent = `${u.name || u.id} (${u.id})${u.account_id_hex ? ` · ${u.account_id_hex}` : ""}`;
    chip.onclick = () => {
      $("cfgStockUid").value = u.id;
      if (u.account_id_hex) $("cfgStockAid").value = u.account_id_hex;
      renderStockUserPicker(users);
    };
    box.appendChild(chip);
  }
}

async function loadHealth() {
  try {
    const h = await api("/api/health");
    state.health = h;

    const isStandalone = !!h.standalone;
    $("standaloneBanner").classList.toggle("hidden", !isStandalone);
    $("moddedIpWrap").classList.toggle("hidden", isStandalone);
    $("moddedPortsDetails").classList.toggle("hidden", isStandalone);
    $("payloadBox").classList.toggle("hidden", isStandalone);
    if (isStandalone) {
      $("usbPathInput").placeholder = "/mnt/usb0/PS4/SAVEDATA";
    }

    const pm = $("pillModded");
    if (h.modded.unified_ready) {
      pm.textContent = isStandalone ? "Modded PS5: Ready (On-Console ELF)" : "Modded PS5: Ready (All-in-One)";
      pm.className = "pill ok";
    } else if (h.modded.savemgr_reachable) {
      pm.textContent = "Modded PS5: SaveMgr Up (Auto-Deploy Worker)";
      pm.className = "pill warn";
    } else {
      pm.textContent = "Modded PS5: Offline";
      pm.className = "pill bad";
    }

    const ps = $("pillStock");
    if (h.stock.profile_synced) {
      ps.textContent = `Stock PS5: Ready (${h.stock.save_count} saves cached)`;
      ps.className = "pill ok";
    } else if (h.stock.pairing_prefix_saved) {
      ps.textContent = "Stock PS5: Paired (Ready)";
      ps.className = "pill ok";
    } else {
      ps.textContent = "Stock PS5: Needs Setup / First Connect";
      ps.className = "pill warn";
    }

    $("btnDownloadElf").classList.toggle("hidden", !h.modded.payload_available);
    $("payloadMissingMsg").classList.toggle("hidden", !!h.modded.payload_available);

    renderStockUserPicker(h.stock.users || []);
    if (h.stock.profile_synced) {
      const inv = await api("/api/stock/saves");
      state.stockSaves = inv.saves || [];
    }
    await loadGamesOverview();
    renderPendingBanner(h.pending_confirmations || []);
    updateSkipCheckboxVisibility();

    if (h.active_job && h.active_job.status === "running" && state.activeJobId !== h.active_job.id) {
      attachJobStream(h.active_job.id, h.active_job.summary);
    }
  } catch {}
}

function renderPendingBanner(pending) {
  const banner = $("pendingBanner");
  if (!pending.length) {
    banner.classList.add("hidden");
    banner.replaceChildren();
    return;
  }
  const item = pending[0];
  banner.classList.remove("hidden");
  banner.replaceChildren();
  const textDiv = document.createElement("div");
  const strong = document.createElement("strong");
  strong.textContent = "Test Required: ";
  const span = document.createElement("span");
  span.textContent = `${item.src_title_id} → ${item.dst_title_id} (${item.target_console.toUpperCase()} PS5). Launch the game to verify your save loads cleanly.`;
  textDiv.append(strong, span);

  const actions = document.createElement("div");
  actions.className = "backup-actions";
  const cbtn = document.createElement("button");
  cbtn.className = "btn small ok";
  cbtn.type = "button";
  cbtn.textContent = "Confirm Working";
  cbtn.onclick = async () => {
    await api(`/api/backups/${encodeURIComponent(item.id)}/confirm`, { method: "POST" });
    await loadHealth();
    await loadBackups();
  };
  const rbtn = document.createElement("button");
  rbtn.className = "btn small danger";
  rbtn.type = "button";
  rbtn.textContent = "Revert to Backup";
  rbtn.onclick = async () => {
    const res = await api("/api/jobs/revert", {
      method: "POST",
      body: JSON.stringify({ bundle_id: item.id }),
    });
    attachJobStream(res.job_id, `Revert ${item.dst_title_id}`);
  };
  actions.append(cbtn, rbtn);
  banner.append(textDiv, actions);
}

function renderLiveStockSelect(jobId, msg) {
  const box = $("liveSelectBox");
  box.classList.remove("hidden");
  box.replaceChildren();
  const title = document.createElement("strong");
  title.textContent = msg.message || "Select a Stock PS5 save to transfer:";
  box.appendChild(title);

  const saves = msg.saves || [];
  if (!saves.length) {
    const p = document.createElement("p");
    p.className = "muted";
    p.textContent = "No PS5 saves found for the selected Stock user. Click Cancel to finish.";
    box.appendChild(p);
    return;
  }

  let selectedEntry = saves[0];
  let chosenModdedTid = saves[0].suggested_modded_title_id || saves[0].title_id;

  const grid = document.createElement("div");
  grid.className = "game-grid";
  grid.style.marginTop = "10px";

  const targetRow = document.createElement("div");
  targetRow.style.marginTop = "10px";
  const targetLabel = document.createElement("label");
  targetLabel.textContent = "Destination Modded Title ID (PPSA#####):";
  const targetInput = document.createElement("input");
  targetInput.type = "text";
  targetInput.maxLength = 9;
  targetInput.value = chosenModdedTid;
  targetRow.append(targetLabel, targetInput);

  function repaintCards() {
    grid.querySelectorAll(".game-card").forEach((el) => {
      el.classList.toggle("selected", Number(el.dataset.entryId) === selectedEntry.entry_id);
    });
  }

  for (const s of saves) {
    const card = document.createElement("button");
    card.type = "button";
    card.dataset.entryId = String(s.entry_id);
    card.className = `game-card ${s.entry_id === selectedEntry.entry_id ? "selected" : ""}`;
    const t = document.createElement("div");
    t.className = "title";
    t.textContent = s.name || s.title_id;
    const m = document.createElement("div");
    m.className = "meta";
    m.textContent = `${s.region || "PS5"} · ${s.title_id} · ${s.owner_name || s.owner}`;
    const sz = document.createElement("div");
    sz.className = "meta";
    sz.textContent = fmtBytes(s.size);
    card.append(t, m, sz);
    card.onclick = () => {
      selectedEntry = s;
      chosenModdedTid = s.suggested_modded_title_id || s.title_id;
      targetInput.value = chosenModdedTid;
      repaintCards();
    };
    grid.appendChild(card);
  }

  const goBtn = document.createElement("button");
  goBtn.type = "button";
  goBtn.className = "btn primary";
  goBtn.style.marginTop = "10px";
  goBtn.textContent = "Download & Transfer Selected Save → Modded PS5";
  goBtn.onclick = async () => {
    goBtn.disabled = true;
    try {
      await api(`/api/jobs/${encodeURIComponent(jobId)}/select`, {
        method: "POST",
        body: JSON.stringify({
          entry_id: selectedEntry.entry_id,
          stock_title_id: selectedEntry.title_id,
          modded_title_id: targetInput.value.trim().toUpperCase(),
        }),
      });
      box.classList.add("hidden");
    } catch (err) {
      goBtn.disabled = false;
      alert(err.message);
    }
  };

  box.append(grid, targetRow, goBtn);
}

function attachJobStream(jobId, title) {
  if (state.activeEventSource) state.activeEventSource.close();
  state.activeJobId = jobId;
  $("jobCard").classList.remove("hidden");
  $("jobTitle").textContent = title || "Job Progress";
  $("stepList").replaceChildren();
  $("jobLog").textContent = "";
  $("promptBox").classList.add("hidden");
  $("liveSelectBox").classList.add("hidden");
  $("btnCancelJob").disabled = false;

  const es = new EventSource(`/api/jobs/${encodeURIComponent(jobId)}/events`);
  state.activeEventSource = es;

  es.onmessage = async (ev) => {
    const msg = JSON.parse(ev.data);
    if (msg.type === "step") {
      const div = document.createElement("div");
      div.className = "step-item";
      div.textContent = msg.message;
      $("stepList").appendChild(div);
    } else if (msg.type === "log") {
      $("jobLog").textContent += `${msg.message}\n`;
      $("jobLog").scrollTop = $("jobLog").scrollHeight;
    } else if (msg.type === "stock_select") {
      renderLiveStockSelect(jobId, msg);
    } else if (msg.type === "prompt") {
      const p = $("promptBox");
      p.classList.remove("hidden", "upload-warn");
      if (msg.kind === "stock_upload") p.classList.add("upload-warn");
      p.replaceChildren();
      const heading = document.createElement("strong");
      heading.textContent = "Action Required on Stock PS5:";
      p.appendChild(heading);

      if (Array.isArray(msg.steps) && msg.steps.length) {
        const list = document.createElement("ol");
        list.className = "prompt-steps";
        for (const stepText of msg.steps) {
          const li = document.createElement("li");
          li.textContent = stepText;
          list.appendChild(li);
        }
        p.appendChild(list);
      } else {
        const body = document.createElement("p");
        body.className = "prompt-msg";
        body.textContent = msg.message || "";
        p.appendChild(body);
      }

      if (msg.kind === "stock_power_on") {
        const wrap = document.createElement("div");
        wrap.style.marginTop = "10px";
        const btn = document.createElement("button");
        btn.className = "btn small primary";
        btn.id = "btnPromptCheckNow";
        btn.type = "button";
        btn.textContent = "Check Now";
        btn.onclick = () =>
          api(`/api/jobs/${encodeURIComponent(jobId)}/retry`, { method: "POST" }).catch(() => {});
        wrap.appendChild(btn);
        p.appendChild(wrap);
      }
    } else if (msg.type === "prompt_clear") {
      $("promptBox").classList.add("hidden");
      $("liveSelectBox").classList.add("hidden");
    } else if (msg.type === "done" || msg.type === "error") {
      const div = document.createElement("div");
      div.className = `step-item ${msg.type === "done" ? "done" : "error"}`;
      div.textContent = msg.message;
      $("stepList").appendChild(div);
      $("promptBox").classList.add("hidden");
      $("liveSelectBox").classList.add("hidden");
      $("btnCancelJob").disabled = true;
      es.close();
      state.activeEventSource = null;
      await loadConfig();
      await loadHealth();
      await loadBackups();
    }
  };
}

$("btnRefreshGames").onclick = loadGamesOverview;

$("btnLiveStockTransfer").onclick = async () => {
  try {
    const res = await api("/api/jobs/stock-browse-transfer", { method: "POST" });
    attachJobStream(res.job_id, "Browse Stock PS5 & Transfer → Modded (1 Session)");
  } catch (err) {
    alert(err.message);
  }
};

$("btnStartTransfer").onclick = async () => {
  const { stock, modded } = currentTitles();
  try {
    const res = await api("/api/jobs/transfer", {
      method: "POST",
      body: JSON.stringify({
        direction: state.direction,
        stock_title_id: stock,
        modded_title_id: modded,
        skip_stock_backup: $("skipStockBackup").checked,
      }),
    });
    attachJobStream(
      res.job_id,
      state.direction === "stock_to_modded"
        ? `Stock (${stock}) → Modded (${modded})`
        : `Modded (${modded}) → Stock (${stock})`
    );
  } catch (err) {
    alert(err.message);
  }
};

$("btnSyncStock").onclick = async () => {
  try {
    const res = await api("/api/jobs/sync-stock", { method: "POST" });
    document.querySelector('[data-tab="transfer"]').click();
    attachJobStream(res.job_id, "Refresh Stock PS5 Save Cache");
  } catch (err) {
    alert(err.message);
  }
};

$("btnPairStock").onclick = async () => {
  try {
    const res = await api("/api/jobs/pair-stock", {
      method: "POST",
      body: JSON.stringify({ stock_ip: $("cfgStockIp").value.trim() }),
    });
    document.querySelector('[data-tab="transfer"]').click();
    attachJobStream(res.job_id, "Pair Stock PS5 (No Account ID)");
  } catch (err) {
    alert(err.message);
  }
};

$("btnCancelJob").onclick = async () => {
  if (!state.activeJobId) return;
  await api(`/api/jobs/${encodeURIComponent(state.activeJobId)}/cancel`, { method: "POST" }).catch(() => {});
};

function renderDetectedAccountChips(accounts) {
  const box = $("detectedAidResults");
  box.replaceChildren();
  if (!accounts || !accounts.length) {
    const span = document.createElement("span");
    span.className = "muted";
    span.textContent = "No non-zero PSN Account IDs found there.";
    box.appendChild(span);
    return;
  }
  for (const a of accounts) {
    const chip = document.createElement("button");
    chip.type = "button";
    chip.className = "chip";
    chip.textContent = `Use ${a.account_id_hex} (decimal ${a.decimal})${a.title_id ? ` · ${a.title_id}` : ""}`;
    chip.onclick = () => {
      $("cfgStockAid").value = a.account_id_hex;
    };
    box.appendChild(chip);
  }
}

$("sfoFileInput").addEventListener("change", async (ev) => {
  const file = ev.target.files?.[0];
  if (!file) return;
  try {
    const buf = await file.arrayBuffer();
    const res = await fetch("/api/detect-account-id/sfo", { method: "POST", body: buf });
    const data = await res.json();
    if (!res.ok) throw new Error(data.detail || `HTTP ${res.status}`);
    renderDetectedAccountChips(data.accounts);
  } catch (err) {
    alert(err.message);
  }
});

$("btnScanUsb").onclick = async () => {
  const pathVal = $("usbPathInput").value.trim();
  if (!pathVal) return;
  try {
    const data = await api("/api/detect-account-id/path", {
      method: "POST",
      body: JSON.stringify({ path: pathVal }),
    });
    renderDetectedAccountChips(data.accounts);
  } catch (err) {
    alert(err.message);
  }
};

async function loadBackups() {
  const data = await api("/api/backups");
  $("backupDiskUsage").textContent = `${fmtBytes(data.total_size_bytes)} used`;
  const list = $("backupList");
  list.replaceChildren();
  if (!data.bundles.length) {
    const empty = document.createElement("div");
    empty.className = "muted";
    empty.textContent = "No backups yet.";
    list.appendChild(empty);
    return;
  }
  for (const b of data.bundles) {
    const card = document.createElement("div");
    card.className = "backup-card";
    const info = document.createElement("div");
    const badge = document.createElement("span");
    badge.className = `badge ${b.status}`;
    badge.textContent = b.status.replace("_", " ");
    const dirStrong = document.createElement("strong");
    dirStrong.style.marginLeft = "8px";
    dirStrong.textContent = b.direction === "stock_to_modded" ? "Stock → Modded" : "Modded → Stock";
    const line1 = document.createElement("div");
    line1.className = "mono";
    line1.style.marginTop = "4px";
    line1.textContent = `${b.src_title_id} → ${b.dst_title_id} · ${fmtBytes(b.size_bytes)}`;
    const line2 = document.createElement("div");
    line2.className = "muted";
    line2.textContent = `${new Date(b.created_at).toLocaleString()} · Target backup: ${
      b.target_existed ? `${b.target_files.length} file(s)` : "none (unplayed)"
    }`;
    info.append(badge, dirStrong, line1, line2);

    const actions = document.createElement("div");
    actions.className = "backup-actions";
    if (b.status === "pending_confirmation") {
      const cbtn = document.createElement("button");
      cbtn.className = "btn small ok";
      cbtn.type = "button";
      cbtn.textContent = "Confirm Working";
      cbtn.onclick = async () => {
        await api(`/api/backups/${encodeURIComponent(b.id)}/confirm`, { method: "POST" });
        await loadHealth();
        await loadBackups();
      };
      actions.appendChild(cbtn);
    }
    if (b.target_existed && b.status !== "in_progress") {
      const rbtn = document.createElement("button");
      rbtn.className = "btn small danger";
      rbtn.type = "button";
      rbtn.textContent = "Revert";
      rbtn.onclick = async () => {
        const res = await api("/api/jobs/revert", {
          method: "POST",
          body: JSON.stringify({ bundle_id: b.id }),
        });
        document.querySelector('[data-tab="transfer"]').click();
        attachJobStream(res.job_id, "Revert Backup");
      };
      actions.appendChild(rbtn);
    }
    const dbtn = document.createElement("button");
    dbtn.className = "btn small secondary";
    dbtn.type = "button";
    dbtn.textContent = "Delete";
    dbtn.onclick = async () => {
      await api(`/api/backups/${encodeURIComponent(b.id)}`, { method: "DELETE" });
      await loadHealth();
      await loadBackups();
    };
    actions.appendChild(dbtn);
    card.append(info, actions);
    list.appendChild(card);
  }
}

$("btnSaveSettings").onclick = async () => {
  try {
    const next = {
      ...state.config,
      stock: {
        ...state.config.stock,
        ip: $("cfgStockIp").value.trim(),
        account_id_hex: $("cfgStockAid").value.trim(),
        user_id_hex: $("cfgStockUid").value.trim(),
        hardware_id: Number($("cfgStockHw").value || 0),
      },
      modded: {
        ...state.config.modded,
        ip: $("cfgModdedIp").value.trim(),
        account_id_hex: $("cfgModdedAid").value.trim(),
        user_id_hex: $("cfgModdedUid").value.trim(),
        savemgr_port: Number($("cfgSavemgrPort").value || 8082),
        loader_port: Number($("cfgLoaderPort").value || 9021),
      },
      keep_last_confirmed: Number($("cfgKeepConfirmed").value || 0),
      upload_display_name: $("cfgDisplayName").value.trim() || "PS5SaveTransfer",
    };
    state.config = await api("/api/config", { method: "PUT", body: JSON.stringify(next) });
    $("settingsMsg").textContent = "Saved!";
    await loadHealth();
    setTimeout(() => ($("settingsMsg").textContent = ""), 2500);
  } catch (err) {
    $("settingsMsg").textContent = err.message;
  }
};

$("btnAddPair").onclick = async () => {
  try {
    await api("/api/game-pairs", {
      method: "POST",
      body: JSON.stringify({
        label: $("newPairLabel").value.trim(),
        stock_title_id: $("newPairStock").value.trim(),
        modded_title_id: $("newPairModded").value.trim(),
      }),
    });
    $("newPairLabel").value = "";
    $("newPairStock").value = "";
    $("newPairModded").value = "";
    await loadConfig();
  } catch (err) {
    alert(err.message);
  }
};

$("btnDiscover").onclick = async () => {
  $("discoverResults").innerHTML = '<span class="muted">Scanning LAN...</span>';
  const data = await api("/api/discover", { method: "POST" });
  const consoles = data.consoles || [];
  const box = $("discoverResults");
  box.replaceChildren();
  if (!consoles.length) {
    box.innerHTML = '<span class="muted">No PS5 consoles responded to DDP SRCH.</span>';
    return;
  }
  for (const c of consoles) {
    const chip = document.createElement("div");
    chip.className = "chip";
    chip.textContent = `${c.name} (${c.host}, FW ${c.firmware}) `;
    const b1 = document.createElement("button");
    b1.className = "btn small secondary";
    b1.type = "button";
    b1.textContent = "Use as Stock";
    b1.onclick = () => {
      $("cfgStockIp").value = c.host;
      state.config.stock.host_id = c.host_id || "";
      state.config.stock.firmware = c.firmware || "";
      $("stockMetaInfo").textContent = `Host ID: ${c.host_id || "—"} · FW: ${c.firmware || "—"}`;
    };
    chip.append(b1);
    if (!state.health?.standalone) {
      const b2 = document.createElement("button");
      b2.className = "btn small secondary";
      b2.type = "button";
      b2.textContent = "Use as Modded";
      b2.onclick = () => {
        $("cfgModdedIp").value = c.host;
        loadModdedUsers();
      };
      chip.append(b2);
    }
    box.appendChild(chip);
  }
};

async function loadModdedUsers() {
  const box = $("moddedUserPicker");
  const ip = $("cfgModdedIp").value.trim() || (state.health?.standalone ? "127.0.0.1" : "");
  const port = Number($("cfgSavemgrPort").value || 8082);
  if (!ip) {
    box.replaceChildren();
    return;
  }
  box.innerHTML = '<span class="muted">Loading modded PS5 users...</span>';
  try {
    const data = await api(
      `/api/modded/users?ip=${encodeURIComponent(ip)}&port=${encodeURIComponent(port)}`
    );
    box.replaceChildren();
    if (!data.reachable) {
      const span = document.createElement("span");
      span.className = "muted";
      span.textContent = data.error || "SaveMgr unreachable";
      box.appendChild(span);
      return;
    }
    const users = data.users || [];
    if (!users.length) {
      box.innerHTML = '<span class="muted">No users found on modded PS5.</span>';
      return;
    }
    const currentUid = $("cfgModdedUid").value.trim().toLowerCase();
    for (const u of users) {
      const btn = document.createElement("button");
      btn.type = "button";
      btn.className = `chip ${currentUid === u.id ? "selected" : ""}`;
      btn.textContent = `${u.name} (${u.id}) · ${u.ps5_save_count} saves${
        u.account_id ? ` · ${u.account_id}` : ""
      }`;
      btn.onclick = () => {
        $("cfgModdedUid").value = u.id;
        if (u.account_id) $("cfgModdedAid").value = u.account_id;
        loadModdedUsers();
      };
      box.appendChild(btn);
    }
  } catch (err) {
    box.replaceChildren();
    const span = document.createElement("span");
    span.className = "muted";
    span.textContent = err.message;
    box.appendChild(span);
  }
}

$("btnLoadModdedUsers").onclick = loadModdedUsers;

(async function init() {
  await loadConfig();
  await loadHealth();
  if (state.health?.standalone) {
    await loadModdedUsers();
  }
  setDirection("stock_to_modded");
})();
