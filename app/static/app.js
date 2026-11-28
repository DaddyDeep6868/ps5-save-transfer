const $ = (id) => document.getElementById(id);

const state = {
  config: null,
  health: null,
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

function updateSkipCheckboxVisibility() {
  const row = $("skipStockBackupRow");
  const synced = state.health?.stock?.profile_synced;
  const { stock } = currentTitles();
  const hasCached = state.stockSaves.some((s) => s.title_id.toUpperCase() === stock);
  if (state.direction === "modded_to_stock" && synced && !hasCached) {
    row.classList.remove("hidden");
  } else {
    row.classList.add("hidden");
    $("skipStockBackup").checked = false;
  }
}

function updateSummary() {
  const { stock, modded } = currentTitles();
  if (!stock || !modded) {
    $("selectedSummary").textContent = "Enter both Stock and Modded PPSA Title IDs.";
    return;
  }
  const same = stock === modded;
  if (state.direction === "stock_to_modded") {
    $("selectedSummary").innerHTML = `<strong>Stock (${stock})</strong> → <strong>Modded (${modded})</strong> · ${
      same ? "Same Title ID (resign Account ID only)" : "Cross-region (decrypt → patch SFO → re-encrypt)"
    }`;
  } else {
    $("selectedSummary").innerHTML = `<strong>Modded (${modded})</strong> → <strong>Stock (${stock})</strong> · ${
      same ? "Same Title ID (resign Account ID only)" : "Cross-region (decrypt → patch SFO → re-encrypt)"
    }`;
  }
  updateSkipCheckboxVisibility();
}

$("stockTitleInput").addEventListener("input", () => {
  state.selectedPairId = null;
  renderPairLists();
  updateSummary();
  loadSiblings($("stockTitleInput").value.trim().toUpperCase(), "modded");
});
$("moddedTitleInput").addEventListener("input", () => {
  state.selectedPairId = null;
  renderPairLists();
  updateSummary();
});

async function loadSiblings(tid, fillTarget) {
  const box = $("siblingSuggestions");
  if (!/^PPSA\d{5}$/.test(tid)) {
    box.innerHTML = "";
    return;
  }
  try {
    const data = await api(`/api/titles/${encodeURIComponent(tid)}/siblings`);
    if (!data.siblings?.length) {
      box.innerHTML = "";
      return;
    }
    box.innerHTML = data.siblings
      .map(
        (s) =>
          `<button class="chip" type="button" data-tid="${s.title_id}">${s.region || "?"} · ${s.title_id} — ${s.name}</button>`
      )
      .join("");
    box.querySelectorAll(".chip").forEach((ch) => {
      ch.onclick = () => {
        if (fillTarget === "modded") $("moddedTitleInput").value = ch.dataset.tid;
        else $("stockTitleInput").value = ch.dataset.tid;
        updateSummary();
      };
    });
  } catch {
    box.innerHTML = "";
  }
}

let searchTimer = null;
$("titleSearchInput").addEventListener("input", () => {
  clearTimeout(searchTimer);
  const q = $("titleSearchInput").value.trim();
  if (!q) {
    $("titleSearchResults").innerHTML = "";
    return;
  }
  searchTimer = setTimeout(async () => {
    try {
      const data = await api(`/api/titles/search?q=${encodeURIComponent(q)}&limit=12`);
      const box = $("titleSearchResults");
      box.innerHTML = (data.results || [])
        .map(
          (r) =>
            `<button class="chip" type="button" data-tid="${r.title_id}">${r.region || "?"} · ${r.title_id} — ${r.name}</button>`
        )
        .join("");
      box.querySelectorAll(".chip").forEach((ch) => {
        ch.onclick = () => {
          $("stockTitleInput").value = ch.dataset.tid;
          if (!$("moddedTitleInput").value.trim()) $("moddedTitleInput").value = ch.dataset.tid;
          updateSummary();
          loadSiblings(ch.dataset.tid, "modded");
        };
      });
    } catch {
      $("titleSearchResults").innerHTML = "";
    }
  }, 200);
});

function selectPair(pair) {
  state.selectedPairId = pair.id;
  $("stockTitleInput").value = pair.stock_title_id;
  $("moddedTitleInput").value = pair.modded_title_id;
  renderPairLists();
  updateSummary();
}

function renderPairLists() {
  const pairs = state.config?.game_pairs || [];
  $("pairList").innerHTML = pairs
    .map(
      (p) => `
      <div class="pair-item ${state.selectedPairId === p.id ? "selected" : ""}" data-id="${p.id}">
        <strong>${p.label}</strong>
        <span class="mono">${p.stock_title_id} ↔ ${p.modded_title_id}</span>
      </div>`
    )
    .join("");
  $("pairList").querySelectorAll(".pair-item").forEach((el) => {
    el.onclick = () => {
      const found = pairs.find((p) => p.id === el.dataset.id);
      if (found) selectPair(found);
    };
  });

  $("settingsPairList").innerHTML = pairs
    .map(
      (p) => `
      <div class="pair-item">
        <div><strong>${p.label}</strong> <span class="mono">${p.stock_title_id} ↔ ${p.modded_title_id}</span></div>
        <button class="btn small danger" data-del="${p.id}" type="button">Remove</button>
      </div>`
    )
    .join("");
  $("settingsPairList").querySelectorAll("[data-del]").forEach((btn) => {
    btn.onclick = async () => {
      await api(`/api/game-pairs/${encodeURIComponent(btn.dataset.del)}`, { method: "DELETE" });
      await loadConfig();
    };
  });
}

async function loadConfig() {
  state.config = await api("/api/config");
  const c = state.config;
  $("cfgStockIp").value = c.stock.ip;
  $("cfgStockAid").value = c.stock.account_id_hex;
  $("cfgStockUid").value = c.stock.user_id_hex;
  $("cfgStockHw").value = c.stock.hardware_id;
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
  }
}

async function loadHealth() {
  try {
    const h = await api("/api/health");
    state.health = h;

    const sm = $("pillSavemgr");
    sm.textContent = h.modded.savemgr_reachable ? "SaveMgr: Ready" : "SaveMgr: Offline";
    sm.className = `pill ${h.modded.savemgr_reachable ? "ok" : "bad"}`;

    const wk = $("pillWorker");
    const wkReady = h.modded.worker_ppr_ready && h.modded.worker_save_ready;
    wk.textContent = wkReady ? "Local Worker: Ready" : "Local Worker: Auto-Deploy";
    wk.className = `pill ${wkReady ? "ok" : "warn"}`;

    const st = $("pillStock");
    st.textContent = h.stock.profile_synced
      ? `Stock Profile: Synced (${h.stock.save_count} saves)`
      : "Stock Profile: Not Synced";
    st.className = `pill ${h.stock.profile_synced ? "ok" : "warn"}`;

    if (h.stock.profile_synced) {
      const inv = await api("/api/stock/saves");
      state.stockSaves = inv.saves || [];
    }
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
    banner.innerHTML = "";
    return;
  }
  const item = pending[0];
  banner.classList.remove("hidden");
  banner.innerHTML = `
    <div>
      <strong>Test Required:</strong>
      <span>${item.src_title_id} → ${item.dst_title_id} (${item.target_console.toUpperCase()} PS5). Launch the game to verify your save loads cleanly.</span>
    </div>
    <div class="backup-actions">
      <button class="btn small ok" id="bannerConfirm" type="button">Confirm Working</button>
      <button class="btn small danger" id="bannerRevert" type="button">Revert to Backup</button>
    </div>`;
  $("bannerConfirm").onclick = async () => {
    await api(`/api/backups/${encodeURIComponent(item.id)}/confirm`, { method: "POST" });
    await loadHealth();
    await loadBackups();
  };
  $("bannerRevert").onclick = async () => {
    const res = await api("/api/jobs/revert", {
      method: "POST",
      body: JSON.stringify({ bundle_id: item.id }),
    });
    attachJobStream(res.job_id, `Revert ${item.dst_title_id}`);
  };
}

function attachJobStream(jobId, title) {
  if (state.activeEventSource) state.activeEventSource.close();
  state.activeJobId = jobId;
  $("jobCard").classList.remove("hidden");
  $("jobTitle").textContent = title || "Job Progress";
  $("stepList").innerHTML = "";
  $("jobLog").textContent = "";
  $("promptBox").classList.add("hidden");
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
    } else if (msg.type === "done" || msg.type === "error") {
      const div = document.createElement("div");
      div.className = `step-item ${msg.type === "done" ? "done" : "error"}`;
      div.textContent = msg.message;
      $("stepList").appendChild(div);
      $("promptBox").classList.add("hidden");
      $("btnCancelJob").disabled = true;
      es.close();
      state.activeEventSource = null;
      await loadHealth();
      await loadBackups();
    }
  };
}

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
    attachJobStream(res.job_id, "Sync Stock PS5 Profile");
  } catch (err) {
    alert(err.message);
  }
};

$("btnCancelJob").onclick = async () => {
  if (!state.activeJobId) return;
  await api(`/api/jobs/${encodeURIComponent(state.activeJobId)}/cancel`, { method: "POST" }).catch(() => {});
};

async function loadBackups() {
  const data = await api("/api/backups");
  $("backupDiskUsage").textContent = `${fmtBytes(data.total_size_bytes)} used`;
  const list = $("backupList");
  if (!data.bundles.length) {
    list.innerHTML = '<div class="muted">No backups yet.</div>';
    return;
  }
  list.innerHTML = data.bundles
    .map(
      (b) => `
      <div class="backup-card">
        <div>
          <span class="badge ${b.status}">${b.status.replace("_", " ")}</span>
          <strong style="margin-left:8px;">${b.direction === "stock_to_modded" ? "Stock → Modded" : "Modded → Stock"}</strong>
          <div class="mono" style="margin-top:4px;">${b.src_title_id} → ${b.dst_title_id} · ${fmtBytes(b.size_bytes)}</div>
          <div class="muted">${new Date(b.created_at).toLocaleString()} · Target backup: ${b.target_existed ? `${b.target_files.length} file(s)` : "none (unplayed)"}</div>
        </div>
        <div class="backup-actions">
          ${b.status === "pending_confirmation" ? `<button class="btn small ok" data-confirm="${b.id}" type="button">Confirm Working</button>` : ""}
          ${b.target_existed && b.status !== "in_progress" ? `<button class="btn small danger" data-revert="${b.id}" type="button">Revert</button>` : ""}
          <button class="btn small secondary" data-delete="${b.id}" type="button">Delete</button>
        </div>
      </div>`
    )
    .join("");

  list.querySelectorAll("[data-confirm]").forEach((btn) => {
    btn.onclick = async () => {
      await api(`/api/backups/${encodeURIComponent(btn.dataset.confirm)}/confirm`, { method: "POST" });
      await loadHealth();
      await loadBackups();
    };
  });
  list.querySelectorAll("[data-revert]").forEach((btn) => {
    btn.onclick = async () => {
      const res = await api("/api/jobs/revert", {
        method: "POST",
        body: JSON.stringify({ bundle_id: btn.dataset.revert }),
      });
      document.querySelector('[data-tab="transfer"]').click();
      attachJobStream(res.job_id, "Revert Backup");
    };
  });
  list.querySelectorAll("[data-delete]").forEach((btn) => {
    btn.onclick = async () => {
      await api(`/api/backups/${encodeURIComponent(btn.dataset.delete)}`, { method: "DELETE" });
      await loadHealth();
      await loadBackups();
    };
  });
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
  if (!consoles.length) {
    $("discoverResults").innerHTML = '<span class="muted">No PS5 consoles responded to DDP SRCH.</span>';
    return;
  }
  $("discoverResults").innerHTML = consoles
    .map(
      (c) => `
      <div class="chip">
        <strong>${c.name}</strong> (${c.host}, FW ${c.firmware})
        <button class="btn small secondary" data-use-stock="${c.host}" type="button">Use as Stock</button>
        <button class="btn small secondary" data-use-modded="${c.host}" type="button">Use as Modded</button>
      </div>`
    )
    .join("");
  $("discoverResults").querySelectorAll("[data-use-stock]").forEach((b) => {
    b.onclick = () => ($("cfgStockIp").value = b.dataset.useStock);
  });
  $("discoverResults").querySelectorAll("[data-use-modded]").forEach((b) => {
    b.onclick = () => {
      $("cfgModdedIp").value = b.dataset.useModded;
      loadModdedUsers();
    };
  });
};

async function loadModdedUsers() {
  const box = $("moddedUserPicker");
  const ip = $("cfgModdedIp").value.trim();
  const port = Number($("cfgSavemgrPort").value || 8082);
  if (!ip) {
    box.innerHTML = "";
    return;
  }
  box.innerHTML = '<span class="muted">Loading modded PS5 users...</span>';
  try {
    const data = await api(
      `/api/modded/users?ip=${encodeURIComponent(ip)}&port=${encodeURIComponent(port)}`
    );
    if (!data.reachable) {
      box.innerHTML = `<span class="muted">${data.error || "SaveMgr unreachable"}</span>`;
      return;
    }
    const users = data.users || [];
    if (!users.length) {
      box.innerHTML = '<span class="muted">No users found on modded PS5.</span>';
      return;
    }
    const currentUid = $("cfgModdedUid").value.trim().toLowerCase();
    box.innerHTML = users
      .map((u) => {
        const sample = u.title_ids.length ? ` (${u.title_ids.slice(0, 4).join(", ")}${u.title_ids.length > 4 ? "…" : ""})` : "";
        const selected = currentUid === u.id.toLowerCase();
        return `<button class="chip" type="button" data-pick-uid="${u.id}" style="${selected ? "border-color:var(--accent);" : ""}">
          <strong>${u.name}</strong> · <span class="mono">${u.id}</span> · ${u.ps5_save_count} PS5 save(s)${sample}
        </button>`;
      })
      .join("");
    box.querySelectorAll("[data-pick-uid]").forEach((btn) => {
      btn.onclick = () => {
        $("cfgModdedUid").value = btn.dataset.pickUid;
        loadModdedUsers();
      };
    });
  } catch (err) {
    box.innerHTML = `<span class="muted">${err.message}</span>`;
  }
}

$("btnLoadModdedUsers").onclick = loadModdedUsers;

(async () => {
  await loadConfig();
  await loadHealth();
  await loadModdedUsers();
  await loadBackups();
  setInterval(loadHealth, 10000);
})();
