(() => {
  "use strict";

  const state = {
    topMode: "trajectories", // "trajectories" | "lance"
    trajView: "list",        // "list" | "detail"
    datasets: [],
    datasetIdx: 0,
    sessions: [],
    harnessFilter: "all",
    modelFilter: "all",
    sessionSearch: "",
    sessionsPage: 0,
    sessionsPageSize: 25,
    selectedSessionKey: null,
    selectedSessionData: null,
    atifTab: "trajectory",   // "trajectory" | "json"
    roleFilter: "all",
    stepSearch: "",
    allExpanded: false,
    lanceSubtab: "rows",     // "rows" | "fragments" | "schema"
    lanceVersion: null,
    lanceOverview: null,
    lanceRows: null,
    rowsOffset: 0,
    rowsLimit: 20,
    inspectedCell: null,
    inspectorMode: "json",
    autoRefreshTimer: null,
  };

  const $ = (id) => document.getElementById(id);

  function escapeHtml(s) {
    return String(s ?? "")
      .replace(/&/g, "&amp;")
      .replace(/</g, "&lt;")
      .replace(/>/g, "&gt;")
      .replace(/"/g, "&quot;")
      .replace(/'/g, "&#39;");
  }

  function formatInt(n) {
    if (n === null || n === undefined) return "—";
    return Number(n).toLocaleString();
  }

  function formatCost(c) {
    return `$${Number(c || 0).toFixed(4)}`;
  }

  function formatBytes(b) {
    if (b === null || b === undefined) return "—";
    const units = ["B", "KB", "MB", "GB"];
    let val = Number(b);
    let idx = 0;
    while (val >= 1024 && idx < units.length - 1) {
      val /= 1024;
      idx += 1;
    }
    return idx === 0 ? `${val} B` : `${val.toFixed(1)} ${units[idx]}`;
  }

  function formatTs(ts) {
    if (!ts) return "—";
    const d = new Date(ts);
    return Number.isNaN(d.getTime()) ? String(ts) : d.toLocaleString();
  }

  function harnessStatusClass(h) {
    const known = new Set(["claude-code", "codex", "cursor", "antigravity"]);
    return known.has(h) ? `harbor-status harbor-status-${h}` : "harbor-status";
  }

  function showBanner(msg) {
    const wrap = $("banner");
    const box = $("banner-text");
    if (!msg) {
      wrap.classList.add("hidden");
      box.textContent = "";
    } else {
      box.textContent = msg;
      wrap.classList.remove("hidden");
    }
  }

  async function apiGet(path) {
    const res = await fetch(path);
    const data = await res.json().catch(() => ({}));
    if (!res.ok) {
      throw new Error(data.error || `HTTP ${res.status}`);
    }
    return data;
  }

  function renderMarkdown(raw) {
    const text = String(raw ?? "");
    const parts = text.split(/(```[\s\S]*?```)/g);
    return parts
      .map((part) => {
        if (part.startsWith("```") && part.endsWith("```")) {
          const inner = part.slice(3, -3).replace(/^[a-zA-Z0-9_-]*\n/, "");
          return `<pre><code>${escapeHtml(inner)}</code></pre>`;
        }
        let html = escapeHtml(part);
        html = html.replace(/`([^`\n]+)`/g, "<code>$1</code>");
        html = html.replace(/\*\*([^*\n]+)\*\*/g, "<strong>$1</strong>");
        html = html.replace(/^### (.+)$/gm, "<h4>$1</h4>");
        html = html.replace(/^## (.+)$/gm, "<h3>$1</h3>");
        html = html.replace(/^# (.+)$/gm, "<h2>$1</h2>");
        return html
          .split(/\n{2,}/)
          .map((p) => `<p>${p.replace(/\n/g, "<br/>")}</p>`)
          .join("");
      })
      .join("");
  }

  function parseMessageParts(message) {
    if (typeof message === "string") {
      return message.length ? [{ type: "text", text: message }] : [];
    }
    if (!Array.isArray(message)) {
      return message ? [{ type: "text", text: JSON.stringify(message, null, 2) }] : [];
    }
    return message.map((part) => {
      if (typeof part === "string") return { type: "text", text: part };
      if (part && typeof part === "object") {
        if (typeof part.text === "string" && (part.type === "text" || part.type === undefined)) {
          return { type: "text", text: part.text };
        }
        const mediaUrl =
          (part.source && part.source.path && typeof part.source.path === "string" && part.source.path.startsWith("data:")
            ? part.source.path
            : null) ||
          (typeof part.url === "string" ? part.url : null);
        if (mediaUrl) {
          return { type: "media", kind: String(part.type || "image"), url: mediaUrl };
        }
        return { type: "other", label: String(part.type || "Non-text") };
      }
      return { type: "other", label: "Non-text" };
    });
  }

  const MAX_MARKDOWN_CHARS = 100000;

  function renderMessageBodyHtml(message) {
    const parts = parseMessageParts(message);
    if (!parts.length) {
      return `<div class="trajectory-message-body"><p class="preview-note">No text content. View JSON for complete message fields.</p></div>`;
    }
    const inner = parts
      .map((part) => {
        if (part.type === "text") {
          if (part.text.length > MAX_MARKDOWN_CHARS) {
            return `<div class="trajectory-text"><p class="preview-note">This block is too large for Markdown preview; showing source text.</p><pre class="wrap">${escapeHtml(part.text)}</pre></div>`;
          }
          return `<div class="trajectory-text"><div class="content-markdown">${renderMarkdown(part.text)}</div></div>`;
        }
        if (part.type === "media") {
          return `<div class="atif-media"><img src="${escapeHtml(part.url)}" alt="${escapeHtml(part.kind)} attachment" loading="lazy" /></div>`;
        }
        return `<p class="preview-note">${escapeHtml(part.label)} block · available in JSON</p>`;
      })
      .join("");
    return `<div class="trajectory-message-body">${inner}</div>`;
  }

  function plainTextOfMessage(message) {
    return parseMessageParts(message)
      .filter((p) => p.type === "text")
      .map((p) => p.text)
      .join("\n");
  }

  function copyText(text, btn) {
    if (!navigator.clipboard) return;
    navigator.clipboard.writeText(String(text ?? "")).then(() => {
      if (!btn) return;
      const orig = btn.textContent;
      btn.textContent = "Copied";
      setTimeout(() => { btn.textContent = orig; }, 1100);
    });
  }

  // ---- Datasets ----
  async function loadDatasets() {
    showBanner(null);
    const data = await apiGet("/api/datasets");
    state.datasets = data.datasets || [];
    const sel = $("dataset-select");
    sel.innerHTML = "";
    state.datasets.forEach((ds, i) => {
      const opt = document.createElement("option");
      opt.value = String(i);
      opt.textContent = ds.name;
      opt.title = ds.lance_uri;
      sel.appendChild(opt);
    });
    if (state.datasetIdx >= state.datasets.length) state.datasetIdx = 0;
    sel.value = String(state.datasetIdx);
    updateDatasetHeaderMeta();
  }

  function updateDatasetHeaderMeta() {
    const ds = state.datasets[state.datasetIdx];
    const pill = $("dataset-mode-pill");
    if (!ds) {
      pill.textContent = "No datasets";
      $("sessions-ds-crumb").textContent = "—";
      $("atif-ds-crumb").textContent = "—";
      $("lance-ds-crumb").textContent = "—";
      return;
    }
    $("sessions-ds-crumb").textContent = ds.name;
    $("atif-ds-crumb").textContent = ds.name;
    $("lance-ds-crumb").textContent = ds.name;
    pill.textContent = ds.exists
      ? `v${ds.lance_version} · ${formatInt(ds.row_count)} rows · ${ds.fragment_count} frags`
      : "Dataset not created yet";
  }

  // ---- View Switching ----
  function syncVisibleViews() {
    $("nav-trajectories").classList.toggle("active", state.topMode === "trajectories");
    $("nav-lance").classList.toggle("active", state.topMode === "lance");

    const showList = state.topMode === "trajectories" && state.trajView === "list";
    const showAtif = state.topMode === "trajectories" && state.trajView === "detail";
    const showLance = state.topMode === "lance";

    $("view-sessions").classList.toggle("hidden", !showList);
    $("view-atif").classList.toggle("hidden", !showAtif);
    $("view-lance").classList.toggle("hidden", !showLance);
  }

  // ---- Harbor Sessions Catalog (Level 1) ----
  async function loadSessions() {
    if (!state.datasets.length) return;
    const data = await apiGet(`/api/datasets/${state.datasetIdx}/sessions`);
    state.sessions = data.sessions || [];
    populateSessionFilters();
    renderSessionsCatalog();

    if (state.trajView === "detail" && state.selectedSessionKey) {
      const stillExists = state.sessions.find(
        (s) => `${s.harness}::${s.session_id}` === state.selectedSessionKey
      );
      if (stillExists) {
        await loadSessionDetail(stillExists.session_id, stillExists.harness);
      } else {
        state.trajView = "list";
        syncVisibleViews();
      }
    }
  }

  function populateSessionFilters() {
    const harnesses = Array.from(new Set(state.sessions.map((s) => s.harness))).sort();
    const models = Array.from(
      new Set(state.sessions.flatMap((s) => s.models || []))
    ).sort();

    const hSel = $("harness-filter");
    if (!harnesses.includes(state.harnessFilter)) state.harnessFilter = "all";
    hSel.innerHTML =
      `<option value="all">All harnesses</option>` +
      harnesses.map((h) => `<option value="${escapeHtml(h)}">${escapeHtml(h)}</option>`).join("");
    hSel.value = state.harnessFilter;

    const mSel = $("model-filter");
    if (!models.includes(state.modelFilter)) state.modelFilter = "all";
    mSel.innerHTML =
      `<option value="all">All models</option>` +
      models.map((m) => `<option value="${escapeHtml(m)}">${escapeHtml(m)}</option>`).join("");
    mSel.value = state.modelFilter;
  }

  function filteredSessions() {
    const q = state.sessionSearch.trim().toLowerCase();
    return state.sessions.filter((s) => {
      if (state.harnessFilter !== "all" && s.harness !== state.harnessFilter) return false;
      if (state.modelFilter !== "all" && !(s.models || []).includes(state.modelFilter)) return false;
      if (!q) return true;
      const hay = `${s.session_id} ${s.harness} ${(s.models || []).join(" ")} ${s.git_repo || ""} ${s.git_branch || ""} ${s.workspace_uri || ""}`.toLowerCase();
      return hay.includes(q);
    });
  }

  function renderSessionsCatalog() {
    const all = state.sessions;
    const totalSteps = all.reduce((acc, s) => acc + (s.step_count || 0), 0);
    const totalSegs = all.reduce((acc, s) => acc + (s.segment_count || 0), 0);
    const totalIn = all.reduce((acc, s) => acc + (s.total_input_tokens || 0), 0);
    const totalCached = all.reduce((acc, s) => acc + (s.total_cached_tokens || 0), 0);
    const totalOut = all.reduce((acc, s) => acc + (s.total_output_tokens || 0), 0);
    const totalCost = all.reduce((acc, s) => acc + (s.total_cost_usd || 0), 0);
    const cachePct = totalIn > 0 ? `${((totalCached / totalIn) * 100).toFixed(1)}%` : "—";

    $("sessions-metrics").innerHTML = [
      ["Sessions", formatInt(all.length), `${formatInt(totalSegs)} Lance segments`],
      ["Total Steps", formatInt(totalSteps), "ATIF-v1.8 stitched"],
      ["Input Tokens", formatInt(totalIn), `Cache hit ${cachePct}`],
      ["Output Tokens", formatInt(totalOut), `${formatInt(totalCached)} cached`],
      ["Cost USD", formatCost(totalCost), `${new Set(all.map((s) => s.harness)).size} harness(es)`],
    ]
      .map(
        ([label, val, sub]) =>
          `<div><span>${escapeHtml(label)}</span><strong>${escapeHtml(val)}</strong><small>${escapeHtml(sub)}</small></div>`
      )
      .join("");

    const items = filteredSessions();
    const totalPages = Math.max(1, Math.ceil(items.length / state.sessionsPageSize));
    if (state.sessionsPage >= totalPages) state.sessionsPage = totalPages - 1;
    const startIdx = state.sessionsPage * state.sessionsPageSize;
    const pageItems = items.slice(startIdx, startIdx + state.sessionsPageSize);

    $("sessions-count-label").textContent = `${formatInt(items.length)} session${items.length === 1 ? "" : "s"}`;
    $("sessions-page-label").textContent = `Page ${state.sessionsPage + 1} of ${totalPages}`;
    $("sessions-prev-btn").disabled = state.sessionsPage <= 0;
    $("sessions-next-btn").disabled = state.sessionsPage >= totalPages - 1;

    const tbody = $("sessions-tbody");
    if (!pageItems.length) {
      tbody.innerHTML = `<tr><td colspan="9" class="harbor-empty">No sessions found. Sync traces with agent_trace_sync_once() or adjust filters.</td></tr>`;
      return;
    }

    tbody.innerHTML = pageItems
      .map(
        (s) => `
        <tr data-sid="${escapeHtml(s.session_id)}" data-harness="${escapeHtml(s.harness)}">
          <td title="${escapeHtml(s.session_id)}">${escapeHtml(s.session_id)}</td>
          <td><span class="${harnessStatusClass(s.harness)}">${escapeHtml(s.harness)}</span></td>
          <td title="${escapeHtml((s.models || []).join(", "))}">${escapeHtml((s.models || []).join(", ") || "—")}</td>
          <td>${formatInt(s.step_count)}</td>
          <td>${formatInt(s.segment_count)}</td>
          <td>${formatInt(s.total_input_tokens)}</td>
          <td>${formatInt(s.total_output_tokens)}</td>
          <td>${formatCost(s.total_cost_usd)}</td>
          <td>${escapeHtml(formatTs(s.last_event_ts))}</td>
        </tr>`
      )
      .join("");

    tbody.querySelectorAll("tr[data-sid]").forEach((tr) => {
      tr.addEventListener("click", () => {
        openSessionDetail(tr.dataset.sid, tr.dataset.harness);
      });
    });
  }

  // ---- Harbor ATIF Trajectory Detail (Level 2) ----
  async function openSessionDetail(sessionId, harness) {
    state.selectedSessionKey = `${harness}::${sessionId}`;
    state.trajView = "detail";
    state.allExpanded = false;
    $("toggle-expand-btn").textContent = "Expand all";
    syncVisibleViews();
    await loadSessionDetail(sessionId, harness);
  }

  async function loadSessionDetail(sessionId, harness) {
    const qs = harness ? `?harness=${encodeURIComponent(harness)}` : "";
    const data = await apiGet(
      `/api/datasets/${state.datasetIdx}/sessions/${encodeURIComponent(sessionId)}${qs}`
    );
    state.selectedSessionData = data;
    renderAtifDetail();
  }

  function renderAtifDetail() {
    const data = state.selectedSessionData;
    if (!data) return;
    const s = data.session;
    const list = filteredSessions();
    const curIdx = list.findIndex(
      (item) => item.session_id === s.session_id && item.harness === s.harness
    );

    $("atif-session-crumb").textContent = s.session_id;
    $("atif-eyebrow").textContent =
      curIdx >= 0
        ? `${s.schema_version || "ATIF-v1.8"} trajectory · Session ${curIdx + 1} of ${formatInt(list.length)}`
        : `${s.schema_version || "ATIF-v1.8"} trajectory`;
    $("atif-title").textContent = s.session_id;

    const metaParts = [
      s.harness,
      (s.models || []).join(", "),
      s.user_id ? `user ${s.user_id}` : null,
      s.git_repo ? `${s.git_repo}${s.git_branch ? ` (${s.git_branch})` : ""}` : null,
      s.workspace_uri,
    ].filter(Boolean);
    $("atif-meta").textContent = metaParts.join(" · ");

    const prevItem = curIdx > 0 ? list[curIdx - 1] : null;
    const nextItem = curIdx >= 0 && curIdx < list.length - 1 ? list[curIdx + 1] : null;
    const prevBtn = $("prev-session-btn");
    const nextBtn = $("next-session-btn");
    prevBtn.disabled = !prevItem;
    nextBtn.disabled = !nextItem;
    prevBtn.onclick = prevItem
      ? () => openSessionDetail(prevItem.session_id, prevItem.harness)
      : null;
    nextBtn.onclick = nextItem
      ? () => openSessionDetail(nextItem.session_id, nextItem.harness)
      : null;

    const summaryBits = [
      `${formatInt((data.steps || []).length)} steps`,
      `${formatInt(s.segment_count)} segment${s.segment_count === 1 ? "" : "s"}`,
      s.total_cost_usd > 0 ? `${formatCost(s.total_cost_usd)} total` : null,
      s.total_input_tokens > 0 ? `${formatInt(s.total_input_tokens)} input tokens` : null,
      s.total_output_tokens > 0 ? `${formatInt(s.total_output_tokens)} output tokens` : null,
      s.total_cached_tokens > 0 ? `${formatInt(s.total_cached_tokens)} cached` : null,
    ].filter(Boolean);
    $("atif-summary-stats").textContent = summaryBits.join(" · ");

    renderAtifSteps();
    renderRawSegments();
  }

  function renderAtifSteps() {
    const data = state.selectedSessionData;
    if (!data) return;
    const s = data.session;
    const q = state.stepSearch.trim().toLowerCase();
    const steps = (data.steps || []).filter((st) => {
      const role = String(st.source || "").toLowerCase();
      if (state.roleFilter !== "all" && role !== state.roleFilter) return false;
      if (!q) return true;
      return JSON.stringify(st).toLowerCase().includes(q);
    });

    const nav = $("atif-step-nav");
    nav.innerHTML = steps
      .map((st, idx) => {
        const sid = st.global_step_idx !== undefined ? st.global_step_idx + 1 : idx + 1;
        return `<a href="#atif-step-${idx}" title="${escapeHtml(st.timestamp || st.source || "")}">#${sid}</a>`;
      })
      .join("");

    const ol = $("atif-steps");
    if (!steps.length) {
      ol.innerHTML = `<li class="harbor-empty">No steps match the current filter.</li>`;
      return;
    }

    const openAttr = state.allExpanded ? "open" : "";
    let prevSeg = null;
    const itemsHtml = steps.map((st, idx) => {
      const role = String(st.source || "unknown").toLowerCase();
      const stepNum = st.global_step_idx !== undefined ? st.global_step_idx + 1 : idx + 1;
      const roleClass = ["agent", "assistant", "user"].includes(role)
        ? `trajectory-source-${role}`
        : "";
      const roleLabel = role === "agent" ? s.harness || "agent" : role;

      const rightBits = [];
      if (st.timestamp) rightBits.push(st.timestamp);
      if (st.model_name) rightBits.push(st.model_name);
      if (st.metrics) {
        if (st.metrics.prompt_tokens) rightBits.push(`in ${formatInt(st.metrics.prompt_tokens)}`);
        if (st.metrics.completion_tokens) rightBits.push(`out ${formatInt(st.metrics.completion_tokens)}`);
        if (typeof st.metrics.cost_usd === "number" && st.metrics.cost_usd > 0) {
          rightBits.push(formatCost(st.metrics.cost_usd));
        }
      }

      let segBanner = "";
      if (st.segment_idx !== undefined && st.segment_idx !== prevSeg) {
        if (prevSeg !== null) {
          segBanner = `<div class="segment-boundary">Segment #${st.segment_idx}</div>`;
        }
        prevSeg = st.segment_idx;
      }

      // Reasoning block with single-line collapsed preview
      let reasoningHtml = "";
      if (typeof st.reasoning_content === "string" && st.reasoning_content.trim()) {
        const preview = st.reasoning_content.replace(/\s+/g, " ").slice(0, 300);
        reasoningHtml = `
          <details class="atif-details" ${openAttr}>
            <summary>
              <span class="atif-detail-label">Reasoning</span>
              <span class="atif-detail-preview">${escapeHtml(preview)}</span>
            </summary>
            ${renderMessageBodyHtml(st.reasoning_content)}
          </details>`;
      }

      // System message with 5-line preview toggle (Harbor SystemMessage pattern)
      let bodyHtml = "";
      if (role === "system") {
        const fullText = plainTextOfMessage(st.message);
        const preview = fullText.split("\n").slice(0, 5).join("\n").slice(0, 600);
        const truncated = preview.length < fullText.length ? "…" : "";
        bodyHtml = `
          <div class="atif-system-message" data-sys-idx="${idx}">
            <pre class="wrap atif-system-preview ${state.allExpanded ? "hidden" : ""}">${escapeHtml(preview || "System message")}${truncated}</pre>
            <div class="atif-system-full ${state.allExpanded ? "" : "hidden"}">${renderMessageBodyHtml(st.message)}</div>
            <button type="button" class="atif-system-toggle">${state.allExpanded ? "Collapse system prompt" : "Expand system prompt"}</button>
          </div>`;
      } else if (st.message !== undefined && st.message !== null && st.message !== "") {
        bodyHtml = renderMessageBodyHtml(st.message);
      }

      // Tool calls with Harbor collapsed preview
      let toolsHtml = "";
      if (Array.isArray(st.tool_calls)) {
        toolsHtml = st.tool_calls
          .map((tc) => {
            const rawArgs = tc.arguments !== undefined ? tc.arguments : tc.arguments_json;
            const argsStr =
              typeof rawArgs === "string"
                ? rawArgs
                : JSON.stringify(rawArgs ?? {}, null, 2);
            const preview = argsStr.replace(/\s+/g, " ").slice(0, 300);
            return `
              <details class="atif-details" ${openAttr}>
                <summary>
                  <span class="atif-detail-label">Tool · ${escapeHtml(tc.function_name || "unknown")}<small>${escapeHtml(tc.tool_call_id || "")}</small></span>
                  <span class="atif-detail-preview">${escapeHtml(preview)}</span>
                </summary>
                <pre class="wrap">${escapeHtml(argsStr)}</pre>
              </details>`;
          })
          .join("");
      }

      // Observations with Harbor collapsed preview
      let obsHtml = "";
      if (st.observation && Array.isArray(st.observation.results)) {
        obsHtml = st.observation.results
          .map((r) => {
            const obsText = plainTextOfMessage(r.content);
            const preview = obsText.replace(/\s+/g, " ").slice(0, 300);
            const subRef =
              Array.isArray(r.subagent_trajectory_ref) && r.subagent_trajectory_ref.length
                ? `<pre class="wrap">${escapeHtml(JSON.stringify(r.subagent_trajectory_ref, null, 2))}</pre>`
                : "";
            return `
              <details class="atif-details" ${openAttr}>
                <summary>
                  <span class="atif-detail-label">Observation${r.source_call_id ? `<small>${escapeHtml(r.source_call_id)}</small>` : ""}</span>
                  <span class="atif-detail-preview">${escapeHtml(preview)}</span>
                </summary>
                ${renderMessageBodyHtml(r.content)}
                ${subRef}
              </details>`;
          })
          .join("");
      }

      return `
        <li id="atif-step-${idx}">
          ${segBanner}
          <article class="trajectory-message" aria-label="Step ${stepNum}: ${escapeHtml(role)}">
            <header class="trajectory-message-header">
              <span class="trajectory-source-badge ${roleClass}">#${stepNum} · ${escapeHtml(roleLabel)}</span>
              <span>${escapeHtml(rightBits.join(" · "))}</span>
            </header>
            ${reasoningHtml}
            ${bodyHtml}
            ${toolsHtml}
            ${obsHtml}
          </article>
        </li>`;
    });

    ol.innerHTML = itemsHtml.join("");

    // Bind system prompt expand/collapse toggles
    ol.querySelectorAll(".atif-system-message").forEach((wrap) => {
      const btn = wrap.querySelector(".atif-system-toggle");
      const preview = wrap.querySelector(".atif-system-preview");
      const full = wrap.querySelector(".atif-system-full");
      btn.addEventListener("click", () => {
        const isExpanded = !full.classList.contains("hidden");
        full.classList.toggle("hidden", isExpanded);
        preview.classList.toggle("hidden", !isExpanded);
        btn.textContent = isExpanded ? "Expand system prompt" : "Collapse system prompt";
      });
    });
  }

  function renderRawSegments() {
    const data = state.selectedSessionData;
    if (!data) return;
    const container = $("raw-segments-list");
    container.innerHTML = (data.raw_segments || [])
      .map(
        (seg) => `
        <details class="atif-details" open>
          <summary>
            <span class="atif-detail-label">Segment #${seg.segment_idx} · steps ${seg.step_start}–${seg.step_end} (${seg.step_count} steps) · ${escapeHtml(seg.schema_version)}</span>
          </summary>
          <pre class="atif-json wrap">${escapeHtml(JSON.stringify(seg.atif, null, 2))}</pre>
        </details>`
      )
      .join("");
  }

  // ---- Lance Storage Viewer ----
  async function loadLanceView() {
    if (!state.datasets.length) return;
    const verQs = state.lanceVersion !== null ? `?version=${state.lanceVersion}` : "";
    const overview = await apiGet(`/api/datasets/${state.datasetIdx}/lance/overview${verQs}`);
    state.lanceOverview = overview;
    renderLanceOverview();
    await loadLanceRows();
  }

  function renderLanceOverview() {
    const ov = state.lanceOverview;
    if (!ov) return;
    $("lance-uri-title").textContent = ov.lance_uri;

    const strip = $("lance-version-strip");
    strip.innerHTML = (ov.versions || [])
      .map((v) => {
        const active = v.version === ov.version ? "active" : "";
        return `<button type="button" class="version-btn ${active}" data-ver="${v.version}" title="${escapeHtml(v.timestamp)}">v${v.version}</button>`;
      })
      .join("");
    strip.querySelectorAll("button").forEach((b) => {
      b.addEventListener("click", async () => {
        state.lanceVersion = Number(b.dataset.ver);
        state.rowsOffset = 0;
        await loadLanceView();
      });
    });

    $("lance-metrics").innerHTML = [
      ["Active Version", `v${ov.version}`, `${(ov.versions || []).length} snapshot(s)`],
      ["Visible Rows", formatInt(ov.row_count), `${formatInt(ov.deleted_row_count)} deleted`],
      ["Fragments", formatInt(ov.fragment_count), "Lance data fragments"],
      ["Total Data Size", formatBytes(ov.total_data_file_bytes), "Physical data files"],
      ["Schema Columns", formatInt((ov.schema || []).length), "Arrow fields"],
    ]
      .map(
        ([k, v, sub]) =>
          `<div><span>${escapeHtml(k)}</span><strong>${escapeHtml(v)}</strong><small>${escapeHtml(sub)}</small></div>`
      )
      .join("");

    const maxBytes = Math.max(
      1,
      ...(ov.fragments || []).map((f) =>
        (f.data_files || []).reduce((acc, df) => acc + (df.file_size_bytes || 0), 0)
      )
    );
    $("fragments-list").innerHTML = (ov.fragments || [])
      .map((f) => {
        const fragBytes = (f.data_files || []).reduce(
          (acc, df) => acc + (df.file_size_bytes || 0),
          0
        );
        const pct = Math.max(4, Math.round((fragBytes / maxBytes) * 100));
        const filesHtml = (f.data_files || [])
          .map(
            (df) => `
            <div class="file-row">
              <span class="file-path" title="${escapeHtml(df.path)}">${escapeHtml(df.path)}</span>
              <span>v${escapeHtml(df.format_version)} · ${formatBytes(df.file_size_bytes)}</span>
            </div>`
          )
          .join("");
        return `
          <div class="frag-card">
            <div class="frag-head">
              <span class="frag-title">Fragment #${f.id}</span>
              <span class="harbor-mode-pill">${formatInt(f.visible_rows)} rows · ${formatBytes(fragBytes)}</span>
            </div>
            <div class="muted-text">
              Physical: ${formatInt(f.physical_rows)} · Visible: ${formatInt(f.visible_rows)} · Deletions: ${formatInt(f.deleted_rows)}
            </div>
            <progress class="size-bar" max="100" value="${pct}"></progress>
            ${filesHtml}
          </div>`;
      })
      .join("");

    $("lance-schema-table").innerHTML = `
      <thead><tr><th>ID</th><th>Column</th><th>Arrow Type</th><th>Nullable</th></tr></thead>
      <tbody>
        ${(ov.schema || [])
          .map(
            (c) =>
              `<tr><td>${c.id}</td><td>${escapeHtml(c.name)}</td><td>${escapeHtml(c.data_type)}</td><td>${c.nullable}</td></tr>`
          )
          .join("")}
      </tbody>`;

    $("lance-versions-table").innerHTML = `
      <thead><tr><th>Version</th><th>Timestamp</th><th>Metadata</th></tr></thead>
      <tbody>
        ${(ov.versions || [])
          .map(
            (v) =>
              `<tr><td>v${v.version}</td><td>${escapeHtml(formatTs(v.timestamp))}</td><td>${escapeHtml(JSON.stringify(v.metadata || {}))}</td></tr>`
          )
          .join("")}
      </tbody>`;
  }

  async function loadLanceRows() {
    const params = new URLSearchParams({
      offset: String(state.rowsOffset),
      limit: String(state.rowsLimit),
    });
    if (state.lanceVersion !== null) params.set("version", String(state.lanceVersion));
    const data = await apiGet(`/api/datasets/${state.datasetIdx}/lance/rows?${params.toString()}`);
    state.lanceRows = data;
    renderLanceRows();
  }

  function renderLanceRows() {
    const data = state.lanceRows;
    if (!data) return;
    const rows = data.rows || [];
    const cols = data.columns || [];
    const start = rows.length ? data.offset + 1 : 0;
    const end = data.offset + rows.length;
    $("rows-range-label").textContent = `Showing rows ${start}–${end} of ${formatInt(data.total_rows)} (v${data.version}) · click any cell to inspect`;
    $("rows-prev-btn").disabled = data.offset <= 0;
    $("rows-next-btn").disabled = data.offset + rows.length >= data.total_rows;

    const head = `<thead><tr><th>#</th>${cols.map((c) => `<th title="${escapeHtml(c.data_type)}">${escapeHtml(c.name)}</th>`).join("")}</tr></thead>`;
    const body = rows
      .map((row, rIdx) => {
        const tds = cols
          .map((c) => {
            const val = row[c.name];
            if (val === null || val === undefined) {
              return `<td class="cell-null" data-r="${rIdx}" data-c="${escapeHtml(c.name)}">NULL</td>`;
            }
            const str = typeof val === "object" ? JSON.stringify(val) : String(val);
            return `<td data-r="${rIdx}" data-c="${escapeHtml(c.name)}" title="Click to inspect">${escapeHtml(str.slice(0, 120))}</td>`;
          })
          .join("");
        return `<tr><td>${data.offset + rIdx}</td>${tds}</tr>`;
      })
      .join("");

    const tbl = $("lance-rows-table");
    tbl.innerHTML = `${head}<tbody>${body}</tbody>`;
    tbl.querySelectorAll("tbody td[data-c]").forEach((td) => {
      td.addEventListener("click", () => {
        tbl.querySelectorAll(".selected-cell").forEach((el) => el.classList.remove("selected-cell"));
        td.classList.add("selected-cell");
        const rIdx = Number(td.dataset.r);
        const colName = td.dataset.c;
        const val = rows[rIdx][colName];
        state.inspectedCell = {
          rowNum: data.offset + rIdx,
          column: colName,
          value: val,
        };
        if (detectTrajectorySteps(val)) {
          state.inspectorMode = "trajectory";
        } else if (state.inspectorMode === "trajectory") {
          state.inspectorMode = "json";
        }
        renderCellInspector();
      });
    });
  }

  function renderJsonTree(val, depth = 0) {
    if (val === null) return `<span class="jt-null">null</span>`;
    if (typeof val === "boolean") return `<span class="jt-bool">${val}</span>`;
    if (typeof val === "number") return `<span class="jt-num">${val}</span>`;
    if (typeof val === "string") return `<span class="jt-str">${escapeHtml(JSON.stringify(val))}</span>`;
    if (Array.isArray(val)) {
      if (val.length === 0) return `<span>[]</span>`;
      const open = depth < 2 ? "open" : "";
      return `<details ${open}><summary class="jt-summary">Array(${val.length})</summary><div class="jt-node">${val
        .slice(0, 100)
        .map((item, i) => `<div><span class="jt-key">[${i}]</span>: ${renderJsonTree(item, depth + 1)}</div>`)
        .join("")}${val.length > 100 ? `<div class="muted-text">… ${val.length - 100} more items</div>` : ""}</div></details>`;
    }
    const keys = Object.keys(val);
    if (keys.length === 0) return `<span>{}</span>`;
    const open = depth < 2 ? "open" : "";
    return `<details ${open}><summary class="jt-summary">Object{${keys.length}}</summary><div class="jt-node">${keys
      .map((k) => `<div><span class="jt-key">${escapeHtml(k)}</span>: ${renderJsonTree(val[k], depth + 1)}</div>`)
      .join("")}</div></details>`;
  }

  function detectTrajectorySteps(val) {
    let parsed = val;
    if (typeof val === "string") {
      try {
        parsed = JSON.parse(val);
      } catch {
        return null;
      }
    }
    const isStep = (x) =>
      x && typeof x === "object" && !Array.isArray(x) && typeof x.source === "string" && "message" in x;
    const candidate =
      parsed && typeof parsed === "object" && !Array.isArray(parsed) && "steps" in parsed
        ? parsed.steps
        : parsed;
    if (isStep(candidate)) return [candidate];
    if (Array.isArray(candidate) && candidate.length > 0 && candidate.every(isStep)) {
      return candidate;
    }
    return null;
  }

  function renderCellInspector() {
    const cell = state.inspectedCell;
    const panel = $("cell-inspector");
    if (!cell) {
      panel.classList.add("hidden");
      return;
    }
    panel.classList.remove("hidden");
    $("inspector-col-name").textContent = cell.column;
    $("inspector-row-meta").textContent = `Row #${cell.rowNum}`;

    const detectedSteps = detectTrajectorySteps(cell.value);
    const trajBtn = $("insp-trajectory-btn");
    trajBtn.classList.toggle("hidden", !detectedSteps);
    if (!detectedSteps && state.inspectorMode === "trajectory") {
      state.inspectorMode = "json";
    }
    document.querySelectorAll("[data-insp-mode]").forEach((b) =>
      b.classList.toggle("active", b.dataset.inspMode === state.inspectorMode)
    );

    const rawStr =
      cell.value === null || cell.value === undefined
        ? "NULL"
        : typeof cell.value === "string"
        ? cell.value
        : JSON.stringify(cell.value, null, 2);

    const body = $("inspector-body");
    if (state.inspectorMode === "trajectory" && detectedSteps) {
      body.innerHTML = `
        <p class="preview-note">${formatInt(detectedSteps.length)} ATIF step(s) detected in cell</p>
        <ol class="atif-steps">
          ${detectedSteps
            .slice(0, 50)
            .map((st, idx) => {
              const role = String(st.source || "unknown").toLowerCase();
              const roleClass = ["agent", "assistant", "user"].includes(role)
                ? `trajectory-source-${role}`
                : "";
              return `
                <li>
                  <article class="trajectory-message">
                    <header class="trajectory-message-header">
                      <span class="trajectory-source-badge ${roleClass}">#${st.step_id ?? idx + 1} · ${escapeHtml(role)}</span>
                      <span>${escapeHtml(st.timestamp || "")}</span>
                    </header>
                    ${renderMessageBodyHtml(st.message)}
                  </article>
                </li>`;
            })
            .join("")}
        </ol>
        ${detectedSteps.length > 50 ? `<p class="preview-note">Showing first 50 of ${formatInt(detectedSteps.length)} steps. Open in the Trajectories tab for full view.</p>` : ""}`;
    } else if (state.inspectorMode === "json") {
      let parsed = cell.value;
      if (typeof cell.value === "string") {
        try {
          parsed = JSON.parse(cell.value);
        } catch {
          parsed = cell.value;
        }
      }
      body.innerHTML = renderJsonTree(parsed, 0);
    } else if (state.inspectorMode === "markdown") {
      body.innerHTML = `<div class="trajectory-text"><div class="content-markdown">${renderMarkdown(rawStr)}</div></div>`;
    } else {
      body.innerHTML = `<pre class="wrap">${escapeHtml(rawStr)}</pre>`;
    }
  }

  // ---- Refresh & Event Wiring ----
  async function refreshActiveView() {
    try {
      await loadDatasets();
      syncVisibleViews();
      if (state.topMode === "trajectories") {
        await loadSessions();
      } else {
        await loadLanceView();
      }
    } catch (err) {
      showBanner(err.message || String(err));
    }
  }

  function initEvents() {
    $("brand-home").addEventListener("click", (e) => {
      e.preventDefault();
      state.topMode = "trajectories";
      state.trajView = "list";
      refreshActiveView();
    });
    $("nav-trajectories").addEventListener("click", () => {
      state.topMode = "trajectories";
      refreshActiveView();
    });
    $("nav-lance").addEventListener("click", () => {
      state.topMode = "lance";
      refreshActiveView();
    });
    $("back-to-sessions").addEventListener("click", (e) => {
      e.preventDefault();
      state.trajView = "list";
      syncVisibleViews();
      renderSessionsCatalog();
    });

    $("dataset-select").addEventListener("change", (e) => {
      state.datasetIdx = Number(e.target.value);
      state.trajView = "list";
      state.selectedSessionKey = null;
      state.lanceVersion = null;
      state.rowsOffset = 0;
      state.sessionsPage = 0;
      state.inspectedCell = null;
      renderCellInspector();
      updateDatasetHeaderMeta();
      refreshActiveView();
    });

    $("refresh-btn").addEventListener("click", () => refreshActiveView());
    $("sessions-refresh-btn").addEventListener("click", () => refreshActiveView());
    $("autorefresh-btn").addEventListener("click", () => {
      const btn = $("autorefresh-btn");
      if (state.autoRefreshTimer) {
        clearInterval(state.autoRefreshTimer);
        state.autoRefreshTimer = null;
        btn.textContent = "Auto: Off";
        btn.classList.remove("btn-active");
      } else {
        state.autoRefreshTimer = setInterval(() => refreshActiveView(), 5000);
        btn.textContent = "Auto: 5s";
        btn.classList.add("btn-active");
      }
    });

    // Sessions catalog controls
    $("session-search").addEventListener("input", (e) => {
      state.sessionSearch = e.target.value;
      state.sessionsPage = 0;
      renderSessionsCatalog();
    });
    $("harness-filter").addEventListener("change", (e) => {
      state.harnessFilter = e.target.value;
      state.sessionsPage = 0;
      renderSessionsCatalog();
    });
    $("model-filter").addEventListener("change", (e) => {
      state.modelFilter = e.target.value;
      state.sessionsPage = 0;
      renderSessionsCatalog();
    });
    $("filter-reset-btn").addEventListener("click", () => {
      state.sessionSearch = "";
      state.harnessFilter = "all";
      state.modelFilter = "all";
      state.sessionsPage = 0;
      $("session-search").value = "";
      $("harness-filter").value = "all";
      $("model-filter").value = "all";
      renderSessionsCatalog();
    });
    $("sessions-page-size").addEventListener("change", (e) => {
      state.sessionsPageSize = Number(e.target.value);
      state.sessionsPage = 0;
      renderSessionsCatalog();
    });
    $("sessions-prev-btn").addEventListener("click", () => {
      state.sessionsPage = Math.max(0, state.sessionsPage - 1);
      renderSessionsCatalog();
    });
    $("sessions-next-btn").addEventListener("click", () => {
      state.sessionsPage += 1;
      renderSessionsCatalog();
    });

    // ATIF detail controls
    $("copy-session-id").addEventListener("click", () => {
      if (state.selectedSessionData) {
        copyText(state.selectedSessionData.session.session_id, $("copy-session-id"));
      }
    });
    $("atif-tab-trajectory").addEventListener("click", () => {
      state.atifTab = "trajectory";
      $("atif-tab-trajectory").setAttribute("aria-selected", "true");
      $("atif-tab-json").setAttribute("aria-selected", "false");
      $("atif-trajectory-panel").classList.remove("hidden");
      $("atif-json-panel").classList.add("hidden");
    });
    $("atif-tab-json").addEventListener("click", () => {
      state.atifTab = "json";
      $("atif-tab-trajectory").setAttribute("aria-selected", "false");
      $("atif-tab-json").setAttribute("aria-selected", "true");
      $("atif-trajectory-panel").classList.add("hidden");
      $("atif-json-panel").classList.remove("hidden");
    });
    $("role-filter").addEventListener("change", (e) => {
      state.roleFilter = e.target.value;
      renderAtifSteps();
    });
    $("step-search").addEventListener("input", (e) => {
      state.stepSearch = e.target.value;
      renderAtifSteps();
    });
    $("toggle-expand-btn").addEventListener("click", () => {
      state.allExpanded = !state.allExpanded;
      $("toggle-expand-btn").textContent = state.allExpanded ? "Collapse all" : "Expand all";
      renderAtifSteps();
    });
    // Mouse wheel horizontal scroll on step navigation strip (Harbor pattern)
    const stepNav = $("atif-step-nav");
    stepNav.addEventListener("wheel", (event) => {
      if (Math.abs(event.deltaY) <= Math.abs(event.deltaX) || stepNav.scrollWidth <= stepNav.clientWidth) {
        return;
      }
      event.preventDefault();
      stepNav.scrollLeft += event.deltaY;
    }, { passive: false });

    // Lance Storage controls
    document.querySelectorAll("[data-lance-tab]").forEach((btn) => {
      btn.addEventListener("click", () => {
        state.lanceSubtab = btn.dataset.lanceTab;
        document.querySelectorAll("[data-lance-tab]").forEach((b) => {
          const active = b === btn;
          b.classList.toggle("active", active);
          b.setAttribute("aria-selected", active ? "true" : "false");
        });
        $("lance-rows-panel").classList.toggle("hidden", state.lanceSubtab !== "rows");
        $("lance-fragments-panel").classList.toggle("hidden", state.lanceSubtab !== "fragments");
        $("lance-schema-panel").classList.toggle("hidden", state.lanceSubtab !== "schema");
      });
    });

    $("rows-prev-btn").addEventListener("click", () => {
      state.rowsOffset = Math.max(0, state.rowsOffset - state.rowsLimit);
      loadLanceRows().catch((err) => showBanner(err.message));
    });
    $("rows-next-btn").addEventListener("click", () => {
      state.rowsOffset += state.rowsLimit;
      loadLanceRows().catch((err) => showBanner(err.message));
    });

    document.querySelectorAll("[data-insp-mode]").forEach((btn) => {
      btn.addEventListener("click", () => {
        state.inspectorMode = btn.dataset.inspMode;
        document.querySelectorAll("[data-insp-mode]").forEach((b) => b.classList.toggle("active", b === btn));
        renderCellInspector();
      });
    });
    $("inspector-copy-btn").addEventListener("click", () => {
      if (!state.inspectedCell) return;
      const v = state.inspectedCell.value;
      copyText(typeof v === "string" ? v : JSON.stringify(v, null, 2), $("inspector-copy-btn"));
    });
    $("inspector-close-btn").addEventListener("click", () => {
      state.inspectedCell = null;
      renderCellInspector();
    });
  }

  initEvents();
  refreshActiveView();
})();
