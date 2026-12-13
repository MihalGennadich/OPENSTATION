/* ===================== PLUGIN RUNTIME v2 & DSP STUDIO ===================== */
(() => {
  const $ = (id) => document.getElementById(id);
  const tabEl = $("tab-plugins");
  if (!tabEl) return;

  let dataState = null;
  let personaVoiceContext = { ready: false, provider: "", voices: [], profile: {}, voiceName: "" };
  let currentModalPluginId = "";
  let dspPushTimer = null;
  let dspBusy = false;
  let dspRevision = 0;
  let refreshRevision = 0;
  const dspQueue = [];

  // Coalesce adjacent slider snapshots, but keep toggle/reset actions in order.
  function scheduleDspWrite(send, delay = 0, snapshot = false) {
    const revision = ++dspRevision;
    clearTimeout(dspPushTimer);
    dspPushTimer = null;
    if (snapshot && dspQueue[dspQueue.length - 1]?.snapshot) dspQueue.pop();
    dspQueue.push({ revision, send, snapshot });
    if (delay) {
      dspPushTimer = setTimeout(() => {
        dspPushTimer = null;
        drainDspWrites();
      }, delay);
    }
    drainDspWrites();
  }

  async function drainDspWrites() {
    if (dspBusy) return;
    dspBusy = true;
    try {
      while (dspQueue.length) {
        if (dspQueue.length === 1 && dspPushTimer) break;
        const { revision, send } = dspQueue.shift();
        try {
          await send(() => revision === dspRevision);
        } catch (err) {
          toast("Ошибка DSP: " + err.message, true);
        }
      }
    } finally {
      dspBusy = false;
    }
  }

  const DSP_PRESETS = [
    { id: "music", label: "Музыка" },
    { id: "cinema", label: "Кино" },
    { id: "speech", label: "Речь" },
    { id: "studio", label: "Studio Hi-Fi" },
    { id: "bass_punch", label: "Deep Bass" },
    { id: "club", label: "Club Bass" },
    { id: "vocal_clarity", label: "Вокал" },
    { id: "night", label: "Ночной" },
    { id: "stock", label: "Без коррекции" },
    { id: "custom", label: "Свой профиль" }
  ];

  async function reqJson(url, method = "GET", body = null) {
    const opts = { method, headers: {} };
    if (body !== null) {
      opts.headers["Content-Type"] = "application/json";
      opts.body = JSON.stringify(body);
    }
    const r = await fetch(url, opts);
    const txt = await r.text();
    let j = {};
    try { j = txt ? JSON.parse(txt) : {}; } catch { j = {}; }
    if (!r.ok || j.ok === false) {
      throw new Error(j.error || ("HTTP " + r.status));
    }
    return j;
  }

  function toast(msg, isErr = false) {
    if (typeof window.showToast === "function") {
      window.showToast(msg, isErr);
      return;
    }
    const el = $("toast");
    if (!el) return;
    el.textContent = msg;
    el.className = "toast show" + (isErr ? " err" : "");
    clearTimeout(toast._t);
    toast._t = setTimeout(() => { el.className = "toast"; }, 3000);
  }

  function fmtVal(val, unit) {
    const num = Number(val || 0);
    if (unit === "дБ") return (num > 0 ? "+" : "") + num.toFixed(1) + " дБ";
    if (unit === "%") return Math.round(num) + "%";
    if (unit === "Гц") return Math.round(num) + " Гц";
    return String(val);
  }

  function renderDspCurveSvg(svg, curve) {
    if (!svg) return;
    svg.replaceChildren();
    const ns = "http://www.w3.org/2000/svg";
    const W = 560, H = 155, padL = 34, padR = 12, padT = 14, padB = 22;
    const plotW = W - padL - padR;
    const plotH = H - padT - padB;
    const yMin = -18, yMax = 14;
    const yForDb = (db) => padT + ((yMax - Math.max(yMin, Math.min(yMax, db))) / (yMax - yMin)) * plotH;

    // dB horizontal grid lines
    for (const db of [12, 6, 0, -6, -12]) {
      const y = yForDb(db);
      const line = document.createElementNS(ns, "line");
      line.setAttribute("x1", String(padL));
      line.setAttribute("x2", String(W - padR));
      line.setAttribute("y1", y.toFixed(1));
      line.setAttribute("y2", y.toFixed(1));
      line.setAttribute("stroke", db === 0 ? "rgba(255,255,255,0.28)" : "rgba(255,255,255,0.08)");
      if (db === 0) line.setAttribute("stroke-dasharray", "4 4");
      svg.appendChild(line);

      const lbl = document.createElementNS(ns, "text");
      lbl.setAttribute("x", String(padL - 5));
      lbl.setAttribute("y", (y + 3).toFixed(1));
      lbl.setAttribute("text-anchor", "end");
      lbl.setAttribute("fill", "rgba(148,163,184,0.85)");
      lbl.setAttribute("font-size", "9.5");
      lbl.textContent = (db > 0 ? "+" : "") + db;
      svg.appendChild(lbl);
    }

    // Frequency vertical guides (20..20000 log10)
    const freqGuides = [
      [30, "30"], [100, "100"], [300, "300"], [1000, "1k"], [3000, "3k"], [10000, "10k"], [20000, "20k"]
    ];
    for (const [hz, txt] of freqGuides) {
      const t = Math.log10(hz / 20) / Math.log10(1000);
      const x = padL + t * plotW;
      const vline = document.createElementNS(ns, "line");
      vline.setAttribute("x1", x.toFixed(1));
      vline.setAttribute("x2", x.toFixed(1));
      vline.setAttribute("y1", String(padT));
      vline.setAttribute("y2", String(H - padB));
      vline.setAttribute("stroke", "rgba(255,255,255,0.06)");
      svg.appendChild(vline);

      const flbl = document.createElementNS(ns, "text");
      flbl.setAttribute("x", x.toFixed(1));
      flbl.setAttribute("y", String(H - 6));
      flbl.setAttribute("text-anchor", "middle");
      flbl.setAttribute("fill", "rgba(148,163,184,0.85)");
      flbl.setAttribute("font-size", "9.5");
      flbl.textContent = txt;
      svg.appendChild(flbl);
    }

    if (!curve || !Array.isArray(curve.totalDb) || curve.totalDb.length < 2) return;

    const traces = [
      { key: "hwWooferDb", color: "#10d281", width: 1.5, dash: "4 3" },
      { key: "hwTweeterDb", color: "#a855f7", width: 1.5, dash: "4 3" },
      { key: "swDb", color: "#38bdf8", width: 2.0, dash: "" },
      { key: "totalDb", color: "#e8c686", width: 2.8, dash: "" }
    ];

    for (const tr of traces) {
      const arr = curve[tr.key];
      if (!Array.isArray(arr) || arr.length < 2) continue;
      const pts = arr.map((g, i) => {
        const x = padL + (i / (arr.length - 1)) * plotW;
        const y = yForDb(g);
        return `${x.toFixed(1)},${y.toFixed(1)}`;
      }).join(" ");

      if (tr.key === "totalDb") {
        const area = document.createElementNS(ns, "polygon");
        const y0 = yForDb(0).toFixed(1);
        area.setAttribute("points", `${padL},${y0} ${pts} ${padL + plotW},${y0}`);
        area.setAttribute("fill", "rgba(232,198,134,0.12)");
        svg.appendChild(area);
      }

      const poly = document.createElementNS(ns, "polyline");
      poly.setAttribute("points", pts);
      poly.setAttribute("fill", "none");
      poly.setAttribute("stroke", tr.color);
      poly.setAttribute("stroke-width", String(tr.width));
      poly.setAttribute("stroke-linejoin", "round");
      poly.setAttribute("stroke-linecap", "round");
      if (tr.dash) poly.setAttribute("stroke-dasharray", tr.dash);
      svg.appendChild(poly);
    }
  }

  function updateDspPluginInPlace(newPlugin) {
    if (!dataState || !Array.isArray(dataState.plugins) || !newPlugin) return;
    const idx = dataState.plugins.findIndex((p) => p.id === newPlugin.id);
    if (idx >= 0) dataState.plugins[idx] = newPlugin;
    dataState.enabledCount = dataState.plugins.filter((p) => p.enabled).length;
    updateHeaderStats();
  }

  function updateHeaderStats() {
    if (!dataState) return;
    const plist = Array.isArray(dataState.plugins) ? dataState.plugins : [];
    const enabledCnt = plist.filter((p) => p.enabled).length;
    if ($("plStatsLine")) {
      $("plStatsLine").textContent =
        `Активных модулей: ${enabledCnt} из ${plist.length} · Системная шина OpenStation v2`;
    }
    const dsp = plist.find((p) => p.id === "dsp");
    const badge = $("plDspQuickBadge");
    if (badge && dsp) {
      const rt = dsp.runtime || {};
      badge.className = "badge " + (dsp.enabled ? "ok" : "");
      badge.textContent = dsp.enabled
        ? `DSP: ${dsp.settings?.preset || "studio"}${rt.hwActive ? " · HW+SW" : ""}`
        : "DSP: Байпас";
    }
  }

  function collectDspSettingsFromDom(root) {
    const s = {};
    root.querySelectorAll("[data-dsp-key]").forEach((el) => {
      const k = el.dataset.dspKey;
      if (el.type === "checkbox") s[k] = Boolean(el.checked);
      else if (el.dataset.dspInt === "1") s[k] = Math.round(Number(el.value || 0));
      else s[k] = Number(el.value || 0);
    });
    const activePreset = root.querySelector(".dsp-presets-bar .seg.active");
    if (activePreset) s.preset = activePreset.dataset.dspPreset || "custom";
    return s;
  }

  function roomLabel(low, mid) {
    return [low && "до 110 Гц " + fmtVal(low, "дБ"), mid && "до 320 Гц " + fmtVal(mid, "дБ")].filter(Boolean).join(" · ");
  }

  function roomProposal(result) {
    const errors = {
      weak: "Сигнал слишком слабый. Проверьте микрофон и громкость.",
      clipping: "Перегрузка микрофона. Уменьшите громкость.",
      noisy: "Замеры не совпали. Повторите в тихой комнате.",
      timeout: "Не хватило аудиокадров. Проверьте микрофон.",
      cancelled: "Замер прерван. Проверьте микрофон и источник звука."
    };
    if (result.state !== "ready") throw new Error(errors[result.state] || "Нет результата замера");
    const { roomLowDb, roomMidDb } = result;
    if (![roomLowDb, roomMidDb].every(v => Number.isFinite(v) && v >= -3 && v <= 0))
      throw new Error("Некорректный результат замера");
    return {roomLowDb, roomMidDb};
  }

  function syncDspDomValues(card, pl) {
    const s = pl.settings || {};
    const rt = pl.runtime || {};
    card.classList.toggle("enabled", Boolean(pl.enabled));
    card.classList.toggle("bypassed", !pl.enabled);

    const sw = card.querySelector(".js-dsp-enable");
    if (sw) sw.checked = Boolean(pl.enabled);

    card.querySelectorAll(".dsp-presets-bar .seg").forEach((b) => {
      b.classList.toggle("active", b.dataset.dspPreset === (s.preset || "studio"));
    });

    card.querySelectorAll("[data-dsp-key]").forEach((el) => {
      const k = el.dataset.dspKey;
      if (!(k in s)) return;
      if (el.type === "checkbox") {
        el.checked = Boolean(s[k]);
      } else if (document.activeElement !== el) {
        el.value = String(s[k]);
      }
      const out = card.querySelector(`[data-dsp-out="${k}"]`);
      if (out) out.textContent = fmtVal(el.value, el.dataset.dspUnit || "");
    });

    const meter = card.querySelector(".js-mix-status");
    meter.textContent = rt.stages === 0 || rt.stages === 1
      ? "PostEQ недоступен. Автобас и коррекция комнаты не применяются."
      : rt.stages !== 2 ? "Ожидаем данные от лаунчера 1.6.79."
      : !pl.enabled || s.preset === "stock" ? "Звуковая обработка отключена."
      : !s.normalizeMix ? "" : rt.attenuationDb >= 0
      ? "Текущее ослабление · " + fmtVal(rt.attenuationDb, "дБ").replace("+", "")
      : "Нет измерения уровня. Запустите музыку и проверьте поддержку RMS.";
    const room = card.querySelector(".js-room-current");
    const low = Number(s.roomLowDb || 0), mid = Number(s.roomMidDb || 0);
    room.textContent = low || mid ? "Сохранено · " + roomLabel(low, mid) : "Коррекция выключена";
    card.querySelector(".js-room-reset").hidden = !low && !mid;
    card.querySelector(".js-dsp-hardware").hidden = !!rt.ti;
    card.querySelector('[data-dsp-act="verify_hw"]').hidden = !!rt.ti;
    const swBadge = card.querySelector(".js-dsp-sw-tag");
    if (swBadge) {
      swBadge.textContent = "Android: " + (rt.androidBackend || "Ожидание");
      swBadge.className = "pl-tag " + (pl.enabled ? "ok" : "");
    }
    const hwBadge = card.querySelector(".js-dsp-hw-tag");
    if (hwBadge) {
      if (rt.ti) {
        hwBadge.textContent = "TI TAS5825M · программный DSP";
        hwBadge.className = "pl-tag";
      } else if (rt.pendingHw) {
        hwBadge.textContent = "Фильтры усилителя обновятся на паузе";
        hwBadge.className = "pl-tag";
      } else if (!rt.hwSupported) {
        hwBadge.textContent = "Амп SY6045S: не обнаружен (SW-режим)";
        hwBadge.className = "pl-tag";
      } else if (!pl.enabled || !s.hwDsp || s.preset === "stock") {
        hwBadge.textContent = "SY6045S I2C: Байпас";
        hwBadge.className = "pl-tag";
      } else if (rt.hwVerified) {
        hwBadge.textContent = "SY6045S 2-002a/2b: Подтверждён";
        hwBadge.className = "pl-tag ok";
      } else {
        hwBadge.textContent = "SY6045S: " + (rt.hwError || rt.hwStatus || "ошибка");
        hwBadge.className = "pl-tag warn";
      }
    }
    const drcBadge = card.querySelector(".js-dsp-drc-tag");
    if (drcBadge) {
      const bothDrc = rt.wooferDrc !== false && rt.tweetersDrc !== false;
      drcBadge.hidden = !!rt.ti;
      drcBadge.textContent = bothDrc ? "HW Лимитер DRC: Защита ВКЛ" : "HW Лимитер DRC: ВЫКЛ";
      drcBadge.className = "pl-tag " + (bothDrc ? "ok" : "err");
    }

    const tele = card.querySelector(".js-dsp-telemetry");
    if (tele) {
      const ap = rt.androidPayload || {};
      const mbcInfo = ap.mbcEnabled
        ? `3-полосный MBC активен (пороги -14..-27 дБFS)`
        : "MBC компрессор в байпасе";
      const limInfo = ap.limiter
        ? `Лимитер ${Number(ap.limiter.thresholdDb ?? -0.5).toFixed(1)} дБ (×${Math.round(ap.limiter.ratio || 4)})`
        : "Лимитер по умолчанию";
      tele.textContent = `${mbcInfo} · ${limInfo} · Статус НЧ EQ: ${rt.wooferEq ? "ВКЛ" : "ВЫКЛ"} / ВЧ EQ: ${rt.tweetersEq ? "ВКЛ" : "ВЫКЛ"}`;
    }

    renderDspCurveSvg(card.querySelector(".dsp-svg"), rt.curve);
  }

  function buildDspStudioCard(pl) {
    const s = pl.settings || {};
    const card = document.createElement("div");
    card.className = "pl-card dsp-studio-card" + (pl.enabled ? " enabled" : " bypassed");
    card.dataset.pluginId = "dsp";

    const slider = (key, label, min, max, step, unit, isInt = false) => `
      <div class="dsp-row">
        <label><span>${label}</span><output data-dsp-out="${key}">${fmtVal(s[key] ?? 0, unit)}</output></label>
        <input type="range" data-dsp-key="${key}" data-dsp-unit="${unit}" data-dsp-int="${isInt ? "1" : "0"}"
               min="${min}" max="${max}" step="${step}" value="${s[key] ?? 0}" />
      </div>`;

    const toggle = (key, label) => `
      <div class="form-row toggle-row" style="margin-bottom:8px;">
        <label style="font-size:0.82rem;">${label}</label>
        <input type="checkbox" data-dsp-key="${key}" ${s[key] ? "checked" : ""} />
      </div>`;

    card.innerHTML = `
      <div class="pl-card-head">
        <div class="pl-card-id">
          <div class="pl-ico"><img class="pl-ico-img" src="${esc(safeIcon(pl.icon, "/sprites/dsp.svg"))}" alt="" aria-hidden="true" /></div>
          <div>
            <div class="pl-name">${esc(pl.name || "DSP Audio Studio")}</div>
            <div class="pl-meta">v${esc(pl.version || "2.0.0")} · Встроенный системный модуль</div>
          </div>
        </div>
        <div style="display:flex; align-items:center; gap:10px;">
          <span class="hint" style="margin:0;">${pl.enabled ? "Активен" : "Байпас"}</span>
          <label class="pl-switch" title="Включить / обойти DSP-обработку (A/B тест)">
            <input type="checkbox" class="js-dsp-enable" ${pl.enabled ? "checked" : ""} />
            <span class="pl-slider"></span>
          </label>
        </div>
      </div>

      <p class="pl-desc">${esc(pl.description || "")}</p>

      <div class="pl-tags">
        <span class="pl-tag js-dsp-sw-tag">Android DSP</span>
        <span class="pl-tag js-dsp-hw-tag">SY6045S I2C</span>
        <span class="pl-tag js-dsp-drc-tag">DRC</span>
        <span class="pl-tag tool">Голос: «Алиса, включи ночной режим DSP»</span>
      </div>

      <div class="dsp-body">
        <div class="dsp-curve-panel">
          <div class="dsp-curve-head">
            <strong style="font-size:0.84rem; color:#f8fafc;">Расчётная АЧХ (20 Гц — 20 кГц)</strong>
            <div class="dsp-legend">
              <span><i class="dsp-dot" style="background:#e8c686;"></i>Итоговая</span>
              <span><i class="dsp-dot" style="background:#38bdf8;"></i>Android SW</span>
              <span><i class="dsp-dot" style="background:#10d281;"></i>НЧ Woofer</span>
              <span><i class="dsp-dot" style="background:#a855f7;"></i>СЧ/ВЧ Tweeters</span>
            </div>
          </div>
          <svg class="dsp-svg" viewBox="0 0 560 155" role="img" aria-label="Частотная характеристика DSP"></svg>
        </div>

        <div style="margin-top:12px;">
          <div class="dsp-presets-bar">
            ${DSP_PRESETS.map((p) => `<button type="button" class="seg${(s.preset || "studio") === p.id ? " active" : ""}" data-dsp-preset="${p.id}">${p.label}</button>`).join("")}
          </div>
        </div>

        <div class="dsp-subcard room-panel">
          <h3>Акустика комнаты · бета</h3>
          <div class="js-room-current"></div>
          <p class="hint">Поставьте музыку на паузу и выберите громкость 10–35%. Станция дважды проиграет короткий сигнал и измерит затухание баса за 4 секунды. Аудио не сохраняется.</p>
          <div class="btn-row">
            <button type="button" class="btn btn-sm js-room-start">Измерить</button>
            <button type="button" class="btn btn-sm js-room-reset" hidden>Снять коррекцию</button>
          </div>
          <p role="status" class="js-room-info"></p>
          <button type="button" class="btn btn-sm btn-accent js-room-apply" hidden>Применить коррекцию</button>
        </div>
        <div class="dsp-cols" style="margin-top:12px;">
          <div class="dsp-subcard">
            <h3>Звучание и динамика</h3>
            ${toggle("autoBass", "Бас на малой громкости")}
            ${toggle("normalizeMix", "Выровнять громкость приложений")}
            <div class="js-mix-status hint" role="status"></div>
            <p class="hint">Автобас работает ниже 45%, кроме режимов речи и ночного. Выравнивание приглушает громкие фрагменты до 6 дБ, если Android передаёт уровень звука.</p>
            ${slider("preGainDb", "Входной гейн (Pre-Gain)", -6, 6, 0.5, "дБ")}
            ${slider("subBassDb", "Глубина баса (60 Гц)", -6, 8, 0.5, "дБ")}
            ${slider("warmthDb", "Теплота мидбаса (110–320 Гц)", -6, 6, 0.5, "дБ")}
            ${slider("presenceDb", "Читаемость речи (1.8 кГц)", -6, 6, 0.5, "дБ")}
            ${slider("trebleAirDb", "Воздух ВЧ (13.5 кГц)", -6, 6, 0.5, "дБ")}
            ${slider("loudnessPct", "Тонкомпенсация (Loudness)", 0, 100, 5, "%", true)}
            ${slider("compAmountPct", "Компрессор 3-полосный (MBC)", 0, 100, 5, "%", true)}
            ${slider("limiterCeilingDb", "Порог брикволл-лимитера", -6, 0, 0.5, "дБ")}
          </div>

          <div class="dsp-subcard js-dsp-hardware">
            <h3>Аппаратный DSP усилителей (SY6045S 48 кГц)</h3>
            ${toggle("hwDsp", "Аппаратные IIR-фильтры SY6045S")}
            ${slider("subsonicHz", "Срез инфранизких (Subsonic ФВЧ)", 25, 90, 1, "Гц", true)}
            ${toggle("notch120", "Режектор 120 Гц (резонанс корпуса)")}
            ${toggle("phaseApf", "Фазовая коррекция 260 Гц (APF)")}
            ${toggle("hwEqSwitch", "Штатный EQ кроссовера (ALSA)")}
            ${toggle("hwLimiter", "Защитный лимитер динамиков (DRC)")}
            <div class="dsp-telemetry-box js-dsp-telemetry">Инициализация телеметрии DSP...</div>
          </div>
        </div>
      </div>

      <div class="pl-card-foot">
        <div class="btn-row" style="margin-top:0;">
          <button type="button" class="btn btn-sm js-dsp-act" data-dsp-act="reset_studio"><img class="sp-ico" src="/sprites/undo.svg" alt="" aria-hidden="true" /> Сбросить в Studio</button>
          <button type="button" class="btn btn-sm js-dsp-act" data-dsp-act="verify_hw"><img class="sp-ico" src="/sprites/search.svg" alt="" aria-hidden="true" /> Проверить I2C</button>
        </div>
        <span class="hint" style="margin:0;">Применяется в реальном времени</span>
      </div>
    `;

    syncDspDomValues(card, pl);

    const measure = card.querySelector(".js-room-start");
    const info = card.querySelector(".js-room-info");
    const applyRoom = card.querySelector(".js-room-apply");
    const resetRoom = card.querySelector(".js-room-reset");
    let proposal = null;
    const writeRoom = settings => {
      if (!settings) return;
      scheduleDspWrite(async isLatest => {
        const res = await reqJson("/api/plugins/settings", "POST", {id: "dsp", settings});
        if (!isLatest()) return;
        if (!res.plugin) throw new Error("Станция не подтвердила настройку");
        updateDspPluginInPlace(res.plugin);
        syncDspDomValues(card, res.plugin);
        proposal = null;
        applyRoom.hidden = true;
        info.textContent = !res.plugin.enabled || res.plugin.settings?.preset === "stock"
          ? "Для коррекции включите DSP и выберите профиль со звуковой обработкой." : "";
      });
    };
    applyRoom.onclick = () => writeRoom(proposal);
    resetRoom.onclick = () => writeRoom({roomLowDb: 0, roomMidDb: 0});
    measure.onclick = async () => {
      if (!confirm("Проиграть два тестовых сигнала через динамики Макса и измерить отклик встроенным микрофоном?")) return;
      measure.disabled = resetRoom.disabled = true;
      applyRoom.hidden = true;
      proposal = null;
      info.textContent = "Начинаем замер…";
      try {
        let result = await reqJson("/api/audio/room", "POST", {playTest:true});
        for (let i=0; result.state === "measuring" && i<18; ++i) {
          info.textContent = "Измеряем затухание · " + (Number(result.progress) || 0) + "%";
          await new Promise(resolve => setTimeout(resolve, 400));
          result = await reqJson("/api/audio/room");
        }
        proposal = roomProposal(result);
        const {roomLowDb, roomMidDb} = proposal;
        info.textContent = roomLowDb || roomMidDb
          ? "Предложение · " + roomLabel(roomLowDb, roomMidDb)
          : "Длительного затухания нет. Дополнительная коррекция не нужна.";
        applyRoom.hidden = !roomLowDb && !roomMidDb;
      } catch (e) { info.textContent = e.message; }
      finally { measure.disabled = resetRoom.disabled = false; }
    };

    const pushDspSettings = (delay = 0) => {
      // Snapshot before another touch can temporarily move a different slider.
      const settings = collectDspSettingsFromDom(card);
      settings.preset = "custom";
      scheduleDspWrite(async (isLatest) => {
        const res = await reqJson("/api/plugins/settings", "POST", { id: "dsp", settings });
        if (!isLatest()) return;
        if (res.plugin) {
          updateDspPluginInPlace(res.plugin);
          syncDspDomValues(card, res.plugin);
        }
        if (!delay) toast("Параметры DSP применены");
      }, delay, true);
    };

    card.querySelector(".js-dsp-enable")?.addEventListener("change", (e) => {
      const next = Boolean(e.target.checked);
      e.target.disabled = true;
      scheduleDspWrite(async (isLatest) => {
        try {
          const res = await reqJson("/api/plugins/toggle", "POST", { id: "dsp", enabled: next });
          if (isLatest() && res.plugin) {
            updateDspPluginInPlace(res.plugin);
            syncDspDomValues(card, res.plugin);
          }
          toast(next ? "DSP процессор включён" : "DSP в режиме байпаса (чистый тракт)");
        } catch (err) {
          e.target.checked = !next;
          toast(err.message, true);
        } finally {
          e.target.disabled = false;
        }
      });
    });

    card.querySelectorAll(".dsp-presets-bar .seg").forEach((btn) => {
      btn.addEventListener("click", () => {
        const preset = btn.dataset.dspPreset;
        if (!preset) return;
        scheduleDspWrite(async (isLatest) => {
          if (!card.querySelector(".js-dsp-enable")?.checked) {
            await reqJson("/api/plugins/toggle", "POST", { id: "dsp", enabled: true });
          }
          const res = await reqJson("/api/plugins/action", "POST", {
            id: "dsp",
            actionId: "set_preset",
            args: { preset }
          });
          if (!isLatest()) return;
          if (res.plugin) {
            updateDspPluginInPlace(res.plugin);
            syncDspDomValues(card, res.plugin);
          }
          toast("Профиль DSP: " + btn.textContent);
        }, 0);
      });
    });

    card.querySelectorAll('input[type="range"][data-dsp-key]').forEach((el) => {
      el.addEventListener("input", () => {
        if (Number(el.dataset.touchScrollUntil || 0) > Date.now()) return;
        const out = card.querySelector(`[data-dsp-out="${el.dataset.dspKey}"]`);
        if (out) out.textContent = fmtVal(el.value, el.dataset.dspUnit || "");
        card.querySelectorAll(".dsp-presets-bar .seg").forEach((b) => {
          b.classList.toggle("active", b.dataset.dspPreset === "custom");
        });
        if (el.dataset.touchPending === "1") return;
        pushDspSettings(320);
      });
      el.addEventListener("change", () => {
        if (Number(el.dataset.touchScrollUntil || 0) > Date.now() || el.dataset.touchPending === "1") return;
        pushDspSettings();
      });
    });

    card.querySelectorAll('input[type="checkbox"][data-dsp-key]').forEach((el) => {
      el.addEventListener("change", () => {
        if (["autoBass", "normalizeMix"].includes(el.dataset.dspKey)) {
          const settings = { [el.dataset.dspKey]: el.checked };
          scheduleDspWrite(async isLatest => {
            const res = await reqJson("/api/plugins/settings", "POST", {id: "dsp", settings});
            if (isLatest() && res.plugin) {
              updateDspPluginInPlace(res.plugin);
              syncDspDomValues(card, res.plugin);
            }
          });
          return;
        }
        if (el.dataset.dspKey === "hwLimiter" && !el.checked) {
          if (!confirm("Отключение аппаратного DRC-лимитера снимает защиту динамиков от перегрузки на высокой громкости. Продолжить?")) {
            el.checked = true;
            return;
          }
        }
        pushDspSettings();
      });
    });

    card.querySelectorAll(".js-dsp-act").forEach((btn) => {
      btn.addEventListener("click", () => {
        const actionId = btn.dataset.dspAct;
        btn.disabled = true;
        scheduleDspWrite(async (isLatest) => {
          try {
            const res = await reqJson("/api/plugins/action", "POST", { id: "dsp", actionId, args: {} });
            if (isLatest() && res.plugin) {
              updateDspPluginInPlace(res.plugin);
              syncDspDomValues(card, res.plugin);
            }
            if (actionId === "verify_hw") {
              toast(res.hwVerified ? "SY6045S регистры проверены и совпадают" : (res.hwSupported ? "Обнаружено расхождение регистров" : "I2C усилитель не найден"));
            } else {
              toast("DSP сброшен в профиль Studio Hi-Fi");
            }
          } catch (err) {
            toast(err.message, true);
          } finally {
            btn.disabled = false;
          }
        });
      });
    });

    return card;
  }

  function buildGenericPluginCard(item) {
    const card = document.createElement("div");
    card.className = "pl-card" + (item.enabled ? " enabled" : "");
    card.innerHTML = `
      <div class="pl-card-head">
        <div class="pl-card-id">
          <div class="pl-ico"><img class="pl-ico-img" src="${esc(safeIcon(item.icon, "/sprites/plugin.svg"))}" alt="" aria-hidden="true" /></div>
          <div>
            <div class="pl-name">${esc(item.name || item.id)}</div>
            <div class="pl-meta">v${esc(item.version || "1.0.0")} · ${esc(item.category || "Локальный модуль")}</div>
          </div>
        </div>
        <label class="pl-switch" title="Включить / выключить модуль">
          <input type="checkbox" class="js-pl-toggle" ${item.enabled ? "checked" : ""} />
          <span class="pl-slider"></span>
        </label>
      </div>
      <p class="pl-desc">${esc(item.description || "")}</p>
      <div class="pl-card-foot">
        <button class="btn btn-sm js-pl-open" type="button">Настройки</button>
      </div>
    `;
    card.querySelector(".js-pl-toggle")?.addEventListener("change", async (e) => {
      const next = Boolean(e.target.checked);
      e.target.disabled = true;
      try {
        await reqJson("/api/plugins/toggle", "POST", { id: item.id, enabled: next });
        await refresh();
      } catch (err) {
        e.target.checked = !next;
        toast(err.message, true);
      } finally {
        e.target.disabled = false;
      }
    });
    card.querySelector(".js-pl-open")?.addEventListener("click", () => openDetailModal(item));
    return card;
  }

  // Plugin icons come from manifests: allow only a same-origin path like /sprites/x.svg.
  function safeIcon(icon, fallback) {
    return typeof icon === "string" && /^\/[A-Za-z0-9._\/-]{1,200}$/.test(icon) && !icon.startsWith("//") ? icon : fallback;
  }

  function esc(s) {
    return String(s == null ? "" : s)
      .replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;")
      .replace(/"/g, "&quot;").replace(/'/g, "&#39;");
  }

  const FACES = [
    { id: "classic", label: "Классическое" },
    { id: "humanoid", label: "Гуманоид" },
    { id: "cyber_demon", label: "Кибер-демон" },
    { id: "symbiote", label: "Симбиот" },
    { id: "cat", label: "Кот" },
    { id: "robot", label: "Робот" },
    { id: "kawaii", label: "Кавай" }
  ];

  function personaColor(p) {
    return (p && p.ringColor) ? p.ringColor : "#00d4ff";
  }

  function setPersonaVoiceContext(status) {
    const ast = status?.assistant || {};
    const cfg = status?.config?.assistant || {};
    const provider = ["gemini", "openai"].includes(ast.provider) ? ast.provider : cfg.mode;
    const entry = (ast.providers || []).find((p) => p.id === provider);
    const voices = (Array.isArray(ast.voices) && ast.provider === provider ? ast.voices : entry?.voices || [])
      .filter((v) => v && typeof v.id === "string" && v.id);
    personaVoiceContext = {
      ready: ["gemini", "openai"].includes(provider) && voices.length > 0,
      provider: provider || "", voices,
      profile: ast.profileOverride || {},
      voiceName: ast.voiceName || (provider === "openai" ? cfg.openaiVoice : cfg.voiceName) || ""
    };
  }

  async function refreshPersonaVoiceContext() {
    setPersonaVoiceContext(await reqJson("/api/status"));
    if (!personaVoiceContext.ready) throw new Error("Голоса активного ассистента пока недоступны");
    return personaVoiceContext;
  }

  function personaVoiceOptions(pl) {
    if (personaVoiceContext.ready) return personaVoiceContext.voices.map((v) => ({
      name: v.id, description: v.label || v.id, male: v.gender === "male"
    }));
    const provider = ["gemini", "openai"].includes(personaVoiceContext.provider) ? personaVoiceContext.provider : "gemini";
    return (Array.isArray(pl.runtime?.voices) ? pl.runtime.voices : [])
      .filter((v) => (v.provider || "gemini") === provider);
  }

  function effectivePersonaVoice(name, pl) {
    const ctx = personaVoiceContext;
    if (!ctx.ready) return name || "";
    if (ctx.voices.some((v) => v.id === name)) return name;
    const profile = ctx.profile;
    if (profile.active && profile.voiceName === name && ctx.voices.some((v) => v.id === profile.effectiveVoiceName))
      return profile.effectiveVoiceName;
    const old = (pl.runtime?.voices || []).find((v) => v.name === name);
    const gender = old?.male === true ? "male" : "female";
    const preferred = ctx.provider === "openai"
      ? (gender === "male" ? "cedar" : "marin")
      : (gender === "male" ? "Charon" : "Aoede");
    return (ctx.voices.find((v) => v.id === preferred) || ctx.voices.find((v) => v.gender === gender) || ctx.voices[0]).id;
  }

  function openPersonaBuilder(pl, persona, voices, onSaved) {
    const rt = pl.runtime || {};
    const editorProvider = personaVoiceContext.ready ? personaVoiceContext.provider : "";
    const base = persona ? { ...persona } : {
      id: "custom_" + Date.now().toString(36),
      name: "", tagline: "", icon: "🙂", voiceName: personaVoiceContext.voiceName || "Leda", faceStyle: "classic",
      ringColor: "#00d4ff", speechStyle: "", characterPrompt: "", greeting: "",
      expressiveness: 50, humor: 50, talkativeness: 50, temperature: 0.8, builtin: false
    };
    // One editor at a time: a double click used to stack two modals over each other.
    document.querySelectorAll(".pl-persona-modal").forEach((m) => m.remove());
    const modal = document.createElement("div");
    modal.className = "pl-persona-modal";
    const female = (voices || []).filter((v) => !v.male);
    const male = (voices || []).filter((v) => v.male);
    const selectedVoice = effectivePersonaVoice(base.voiceName, pl);
    const opt = (v) => `<option value="${esc(v.name)}" ${v.name === selectedVoice ? "selected" : ""}>${esc(v.name)} — ${esc(v.description || "")}</option>`;
    modal.innerHTML = `
      <div class="pl-persona-sheet">
        <div class="pl-persona-sheet-head">
          <strong>${persona ? "Настроить персонажа" : "Новый персонаж"}</strong>
          <button type="button" class="btn btn-sm js-pb-close">✕</button>
        </div>
        <div class="pl-persona-form">
          <div class="form-row"><label>Имя</label><input type="text" class="js-pb-name" maxlength="48" value="${esc(base.name)}" placeholder="Например, Пятница" /></div>
          <div class="form-row"><label>Роль / подпись</label><input type="text" class="js-pb-tagline" maxlength="80" value="${esc(base.tagline)}" placeholder="Кто это и чем интересен" /></div>
          <div class="form-row"><label>Эмодзи</label><input type="text" class="js-pb-icon" maxlength="4" value="${esc(base.icon)}" /></div>
          <div class="form-row"><label>Голос</label>
            <select class="js-pb-voice">
              <optgroup label="Женские">${female.map(opt).join("")}</optgroup>
              <optgroup label="Мужские">${male.map(opt).join("")}</optgroup>
            </select>
            <div class="hint">Голоса ${esc(editorProvider || "ассистента")}.${selectedVoice !== base.voiceName ? " Вместо " + esc(base.voiceName) + " выбран совместимый " + esc(selectedVoice) + "." : ""}</div>
          </div>
          <div class="form-row"><label>LED-лицо</label>
            <select class="js-pb-face">${FACES.map((f) => `<option value="${f.id}" ${f.id === base.faceStyle ? "selected" : ""}>${f.label}</option>`).join("")}</select>
          </div>
          <div class="form-row"><label>Цвет кольца</label><input type="color" class="js-pb-color" value="${esc(personaColor(base))}" /></div>
          <div class="form-row"><label>Стиль речи</label><input type="text" class="js-pb-speech" maxlength="80" value="${esc(base.speechStyle)}" placeholder="коротко, с иронией" /></div>
          ${sliderRow("pb-exp", "Эмоциональность", base.expressiveness)}
          ${sliderRow("pb-humor", "Юмор", base.humor)}
          ${sliderRow("pb-talk", "Разговорчивость", base.talkativeness)}
          <div class="form-row"><label>Температура <output class="js-pb-temp-out">${Number(base.temperature).toFixed(2)}</output></label>
            <input type="range" class="js-pb-temp" min="0.3" max="1.4" step="0.05" value="${Number(base.temperature)}" /></div>
          <div class="form-row"><label>Характер (system prompt)</label><textarea class="js-pb-prompt" rows="4" maxlength="600">${esc(base.characterPrompt)}</textarea></div>
          <div class="form-row"><label>Приветствие</label><textarea class="js-pb-greet" rows="2" maxlength="200">${esc(base.greeting)}</textarea></div>
        </div>
        <div class="btn-row">
          <button type="button" class="btn btn-sm js-pb-preview">🔊 Послушать в образе</button>
          <button type="button" class="btn btn-sm btn-accent js-pb-save">${persona ? "Сохранить и включить" : "Создать и включить"}</button>
        </div>
        <div class="hint js-pb-status"></div>
      </div>`;
    document.body.appendChild(modal);
    guardTouchScrollControls(modal);
    const q = (cls) => modal.querySelector(cls);
    const status = q(".js-pb-status");
    if (editorProvider === "openai") {
      q(".js-pb-temp").disabled = true;
      const hint = document.createElement("div"); hint.className = "hint";
      hint.textContent = "Температура применяется только в Gemini; значение сохранится для этого сервиса.";
      q(".js-pb-temp").parentElement.appendChild(hint);
    }
    q(".js-pb-temp").addEventListener("input", (e) => {
      q(".js-pb-temp-out").textContent = Number(e.target.value).toFixed(2);
    });
    q(".js-pb-close").addEventListener("click", () => modal.remove());
    const collect = () => ({
      id: base.id,
      name: q(".js-pb-name").value.trim(),
      tagline: q(".js-pb-tagline").value.trim(),
      icon: q(".js-pb-icon").value.trim() || "🙂",
      voiceName: q(".js-pb-voice").value,
      faceStyle: q(".js-pb-face").value,
      ringColor: q(".js-pb-color").value,
      speechStyle: q(".js-pb-speech").value.trim(),
      characterPrompt: q(".js-pb-prompt").value.trim(),
      greeting: q(".js-pb-greet").value.trim(),
      expressiveness: Number(q(".js-pb-exp").value),
      humor: Number(q(".js-pb-humor").value),
      talkativeness: Number(q(".js-pb-talk").value),
      temperature: Number(q(".js-pb-temp").value)
    });
    q(".js-pb-preview").addEventListener("click", async () => {
      const p = collect();
      if (!p.greeting) return toast("Добавьте приветствие для прослушки", true);
      try {
        status.textContent = "Запрашиваю прослушивание…";
        const ctx = await refreshPersonaVoiceContext();
        if (ctx.provider !== editorProvider || !ctx.voices.some((v) => v.id === p.voiceName))
          throw new Error("Сервис ассистента изменился. Откройте редактор заново, чтобы выбрать его голос.");
        await reqJson("/api/plugins/action", "POST", { id: "live-personas", actionId: "preview", args: { voice: p.voiceName, text: p.greeting } });
        status.textContent = "Запрошено прослушивание: " + p.voiceName;
      } catch (err) { status.textContent = "Ошибка: " + err.message; }
    });
    q(".js-pb-save").addEventListener("click", async () => {
      const p = collect();
      if (!p.name) return toast("Укажите имя персонажа", true);
      if (!p.characterPrompt) p.characterPrompt = "Ты — " + p.name + ", живой собеседник.";
      if (!p.greeting) p.greeting = "Привет! Я " + p.name + ".";
      try {
        status.textContent = "Сохраняю…";
        if (editorProvider) {
          const ctx = await refreshPersonaVoiceContext();
          if (ctx.provider !== editorProvider || !ctx.voices.some((v) => v.id === p.voiceName))
            throw new Error("Сервис ассистента изменился. Откройте редактор заново, чтобы выбрать его голос.");
        }
        await reqJson("/api/plugins/action", "POST", { id: "live-personas", actionId: "save_persona", args: { persona: p } });
        modal.remove();
        toast("Персонаж «" + p.name + "» включён");
        if (onSaved) onSaved();
      } catch (err) { status.textContent = "Ошибка: " + err.message; }
    });
  }

  function sliderRow(cls, label, value) {
    return `<div class="form-row"><label>${label} <output class="js-${cls}-out">${value}</output></label>
      <input type="range" class="js-${cls}" min="0" max="100" step="5" value="${value}" /></div>`;
  }

  function buildPersonaCard(pl) {
    const rt = pl.runtime || {};
    const s = pl.settings || {};
    const personas = Array.isArray(rt.personas) ? rt.personas : [];
    const voices = personaVoiceOptions(pl);
    const profile = personaVoiceContext.profile || {};
    const effectiveVoice = profile.active ? (profile.effectiveVoiceName || rt.activeVoice) : personaVoiceContext.voiceName;
    const activeId = rt.activePersona || s.activePersona || "alice_live";
    const card = document.createElement("div");
    card.className = "pl-card persona-studio" + (pl.enabled ? " enabled" : "");
    card.dataset.pluginId = pl.id;

    const chip = (p) => `
      <div class="persona-chip${p.id === activeId ? " active" : ""}" data-persona="${esc(p.id)}">
        <div class="persona-ico" style="box-shadow:0 0 0 2px ${esc(personaColor(p))} inset">${esc(p.icon || "🙂")}</div>
        <div class="persona-name">${esc(p.name)}${p.builtin ? "" : " · свой"}</div>
        <div class="persona-sub">${esc(p.tagline || p.speechStyle || "")}</div>
        <div class="persona-meta"><span>${esc(p.voiceName)}${personaVoiceContext.ready && effectivePersonaVoice(p.voiceName, pl) !== p.voiceName ? " → " + esc(effectivePersonaVoice(p.voiceName, pl)) : ""}</span> · <span>${esc(p.faceStyle)}</span></div>
        <div class="persona-actions">
          <button type="button" class="btn btn-xs js-p-select">Включить</button>
          <button type="button" class="btn btn-xs js-p-preview" title="Прослушать">🔊</button>
          <button type="button" class="btn btn-xs js-p-edit" title="${p.builtin ? "Клонировать" : "Изменить"}">✎</button>
          ${p.builtin ? "" : '<button type="button" class="btn btn-xs js-p-del" title="Удалить">🗑</button>'}
        </div>
      </div>`;

    card.innerHTML = `
      <div class="pl-card-head">
        <div class="pl-card-id">
          <div class="pl-ico"><img class="pl-ico-img" src="/sprites/plugin.svg" alt="" aria-hidden="true" /></div>
          <div>
            <div class="pl-name">${esc(pl.name)}</div>
            <div class="pl-meta">v${esc(pl.version)} · Живые персонажи · ${esc(voices.length)} голосов</div>
          </div>
        </div>
        <label class="pl-switch" title="Включить студию персонажей">
          <input type="checkbox" class="js-pers-toggle" ${pl.enabled ? "checked" : ""} />
          <span class="pl-slider"></span>
        </label>
      </div>
      <div class="persona-current">
        <span>Сейчас: <strong>${esc(rt.activeName || "Алиса")}</strong> · голос ${esc(effectiveVoice || "—")}${profile.voiceAdapted ? " (адаптирован)" : ""} · пауза ${esc(rt.followUpSec ?? 8)} с</span>
        <span class="pl-tag ${pl.enabled ? "ok" : ""}">${pl.enabled ? "Активна" : "Выключена"}</span>
      </div>
      <div class="persona-grid">${personas.map(chip).join("")}</div>
      <div class="btn-row persona-toolbar">
        <button type="button" class="btn btn-sm js-p-new">+ Создать своего</button>
        <button type="button" class="btn btn-sm js-p-reset">↺ Сбросить к встроенным</button>
        <span class="hint">Своих: ${personas.filter((p) => !p.builtin).length}/20</span>
      </div>
      <div class="persona-toggles">
        ${toggleRow("humanSpeech", "Живая речь", s.humanSpeech !== false)}
        ${toggleRow("affectiveDialog", "Эмоциональный диалог", s.affectiveDialog !== false)}
        ${toggleRow("sessionMemory", "Память беседы", s.sessionMemory !== false)}
        ${toggleRow("keepWakeWordOnSwitch", "Не менять слово активации", s.keepWakeWordOnSwitch !== false)}
        <div class="persona-pause">
          <span>Пауза диалога:</span>
          ${[4, 10, 18].map((n) => `<button type="button" class="seg js-p-followup${Number(rt.followUpSec ?? 8) === n ? " active" : ""}" data-sec="${n}">${n} с</button>`).join("")}
        </div>
      </div>
      <div class="pl-card-foot">
        <button type="button" class="btn btn-sm js-p-mem">Сбросить диалог</button>
        <span class="hint" style="margin:0;">Память: ${esc(rt.memoryCount || 0)} реплик</span>
      </div>`;

    if (personaVoiceContext.provider === "openai") {
      const affective = card.querySelector('[data-toggle="affectiveDialog"]');
      if (affective) { affective.disabled = true; affective.parentElement.title = "Эта настройка применяется только в Gemini"; }
    }

    const patch = async (settings, quiet) => {
      try {
        await reqJson("/api/plugins/settings", "POST", { id: "live-personas", settings });
        if (!quiet) toast("Настройки персонажей сохранены");
        await refresh();
      } catch (err) { toast(err.message, true); }
    };

    card.querySelectorAll("[data-toggle]").forEach((el) => {
      el.addEventListener("change", () => {
        const out = {};
        card.querySelectorAll("[data-toggle]").forEach((x) => { out[x.dataset.toggle] = x.checked; });
        patch(out, false);
      });
    });

    card.querySelector(".js-pers-toggle")?.addEventListener("change", async (e) => {
      const next = Boolean(e.target.checked);
      try {
        await reqJson("/api/plugins/toggle", "POST", { id: "live-personas", enabled: next });
        toast(next ? "Студия персонажей включена" : "Студия выключена, голос и лицо сброшены");
        await refresh();
      } catch (err) { e.target.checked = !next; toast(err.message, true); }
    });

    card.querySelectorAll(".js-p-followup").forEach((btn) => {
      btn.addEventListener("click", () => patch({ followUpSec: Number(btn.dataset.sec) }));
    });

    card.querySelectorAll(".persona-chip").forEach((el) => {
      const id = el.dataset.persona;
      const p = personas.find((x) => x.id === id);
      el.querySelector(".js-p-select")?.addEventListener("click", async () => {
        try {
          await reqJson("/api/plugins/action", "POST", { id: "live-personas", actionId: "select", args: { persona: id, applyVisuals: true, greet: true } });
          toast("Включён персонаж: " + (p?.name || id));
          await refresh();
        } catch (err) { toast(err.message, true); }
      });
      el.querySelector(".js-p-preview")?.addEventListener("click", async () => {
        try {
          await refreshPersonaVoiceContext();
          const voice = effectivePersonaVoice(p?.voiceName, pl);
          await reqJson("/api/plugins/action", "POST", { id: "live-personas", actionId: "preview", args: { voice, text: p?.greeting } });
          toast("Запрошено прослушивание: " + voice + (voice !== p?.voiceName ? " (вместо " + p?.voiceName + ")" : ""));
        } catch (err) { toast(err.message, true); }
      });
      el.querySelector(".js-p-edit")?.addEventListener("click", () => {
        const src = p ? { ...p } : null;
        if (src && src.builtin) { src.id = "custom_" + Date.now().toString(36); src.name = src.name + " (мой)"; src.builtin = false; }
        openPersonaBuilder(pl, src, voices, refresh);
      });
      el.querySelector(".js-p-del")?.addEventListener("click", async () => {
        if (!confirm("Удалить персонажа " + (p?.name || id) + "?")) return;
        try {
          await reqJson("/api/plugins/action", "POST", { id: "live-personas", actionId: "delete_persona", args: { id } });
          toast("Персонаж удалён");
          await refresh();
        } catch (err) { toast(err.message, true); }
      });
    });

    card.querySelector(".js-p-new")?.addEventListener("click", () => openPersonaBuilder(pl, null, voices, refresh));
    card.querySelector(".js-p-reset")?.addEventListener("click", async () => {
      if (!confirm("Удалить всех своих персонажей и вернуть встроенных?")) return;
      try {
        await reqJson("/api/plugins/action", "POST", { id: "live-personas", actionId: "reset", args: {} });
        toast("Вернул встроенных персонажей");
        await refresh();
      } catch (err) { toast(err.message, true); }
    });
    card.querySelector(".js-p-mem")?.addEventListener("click", async () => {
      try {
        await reqJson("/api/plugins/action", "POST", { id: "live-personas", actionId: "memory_clear", args: {} });
        toast("Память беседы очищена");
        await refresh();
      } catch (err) { toast(err.message, true); }
    });

    return card;
  }

  function toggleRow(key, label, checked) {
    return `<label class="persona-toggle"><input type="checkbox" data-toggle="${key}" ${checked ? "checked" : ""} /><span>${label}</span></label>`;
  }

  function buildAlertsCard(pl) {
    const rt = pl.runtime || {};
    const s = rt.settings || pl.settings || {};
    const alarm = rt.alarm || {};
    const card = document.createElement("div");
    card.className = "pl-card alerts-card" + (alarm.active ? " alarm" : "") + (pl.enabled ? " enabled" : "");
    card.dataset.pluginId = pl.id;

    const num = (key, label, min, max, step) => `
      <div class="form-row"><label>${label}</label>
        <input type="number" data-alert-key="${key}" min="${min}" max="${max}" step="${step}" value="${esc(s[key] ?? "")}" /></div>`;
    const text = (key, label, ph) => `
      <div class="form-row"><label>${label}</label>
        <input type="text" data-alert-key="${key}" value="${esc(s[key] ?? "")}" placeholder="${esc(ph || "")}" /></div>`;
    const tog = (key, label) => `
      <label class="alerts-toggle"><input type="checkbox" data-alert-key="${key}" ${s[key] !== false ? "checked" : ""} /><span>${label}</span></label>`;

    card.innerHTML = `
      <div class="pl-card-head">
        <div class="pl-card-id">
          <div class="pl-ico"><img class="pl-ico-img" src="/sprites/plugin.svg" alt="" aria-hidden="true" /></div>
          <div>
            <div class="pl-name">${esc(pl.name)}</div>
            <div class="pl-meta">v${esc(pl.version)} · radar-map · open-meteo · МЧС RSS</div>
          </div>
        </div>
        <label class="pl-switch" title="Включить мониторинг">
          <input type="checkbox" class="js-alerts-toggle" ${pl.enabled ? "checked" : ""} />
          <span class="pl-slider"></span>
        </label>
      </div>
      <div class="alerts-status ${alarm.active ? "alarm" : "ok"}">
        <div class="alerts-status-title">${alarm.active ? esc(alarm.title || "ТРЕВОГА") : "Спокойно"}</div>
        <div class="alerts-status-sub">${alarm.active ? esc(alarm.detail || alarm.place || "") : "Активных угроз нет"}</div>
        <div class="alerts-status-meta">
          <span>радар: ${esc(rt.radarStatus || "—")}</span>
          <span>погода: ${esc(rt.weatherStatus || "—")}</span>
          <span>море: ${esc(rt.marineStatus || "—")}</span>
          <span>опрос: ${esc(rt.lastPollSec ?? "—")} с назад</span>
        </div>
      </div>
      <div class="alerts-grid">
        <div class="alerts-subcard">
          <h3>Что отслеживать</h3>
          ${tog("bpla", "БПЛА")}
          ${tog("rocket", "Ракеты")}
          ${tog("wind", "Сильный ветер")}
          ${tog("sea_storm", "Шторм на море")}
          ${tog("voice", "Голосовое оповещение")}
          ${tog("chime", "Сирена перед оповещением")}
          ${tog("led", "LED-анимации и индикация")}
          ${tog("announce_clear", "Озвучивать отбой")}
        </div>
        <div class="alerts-subcard">
          <h3>Где и как</h3>
          <div class="form-row"><label>Область</label>
            <select data-alert-key="scope">
              <option value="city" ${s.scope === "city" ? "selected" : ""}>Город</option>
              <option value="region" ${s.scope === "region" ? "selected" : ""}>Регион</option>
            </select>
          </div>
          ${text("city", "Город", "например, Воронеж")}
          ${text("region", "Регион", "например, Воронежская область")}
          ${num("pollSec", "Интервал опроса, сек", 20, 300, 5)}
          ${num("windThresholdMs", "Порог ветра, м/с", 3, 60, 1)}
          ${num("waveThresholdM", "Порог волны, м", 0.2, 15, 0.1)}
          ${num("repeatMin", "Повтор оповещения, мин", 1, 60, 1)}
          ${num("radiusKm", "Радиус поиска города, км", 5, 500, 5)}
          ${text("mchsRssUrl", "RSS МЧС (необязательно)", "https://.../rss")}
          <div class="form-row"><label>Токен webhook</label>
            <input type="password" data-alert-key="webhookToken" value="" placeholder="${s.webhookToken ? "токен задан (скрыт)" : "не задан"}" /></div>
        </div>
      </div>
      <div class="btn-row alerts-actions">
        <button type="button" class="btn btn-sm btn-accent js-alerts-save">Сохранить</button>
        <button type="button" class="btn btn-sm js-alerts-act" data-act="check">Проверить сейчас</button>
        <button type="button" class="btn btn-sm js-alerts-act" data-act="ack">Подтвердить</button>
        <button type="button" class="btn btn-sm js-alerts-act" data-act="reset">Сбросить</button>
        <button type="button" class="btn btn-sm js-alerts-act" data-act="test_bpla">Тест БПЛА</button>
        <button type="button" class="btn btn-sm js-alerts-act" data-act="test_rocket">Тест ракеты</button>
        <button type="button" class="btn btn-sm js-alerts-act" data-act="test_wind">Тест ветра</button>
        <button type="button" class="btn btn-sm js-alerts-act" data-act="test_storm">Тест шторма</button>
      </div>
      <div class="hint">Webhook: <code>${esc(location.origin)}/api/plugins/alerts/webhook</code> · JSON <code>{"type":"bpla","text":"...","place":"...","token":"..."}</code>${rt.webhook ? "" : " · маршрут не зарегистрирован"}${s.webhookToken ? "" : " · <strong>задайте токен</strong>: без него webhook отключён"}</div>`;

    card.querySelector(".js-alerts-toggle")?.addEventListener("change", async (e) => {
      const next = Boolean(e.target.checked);
      try {
        await reqJson("/api/plugins/toggle", "POST", { id: "alerts", enabled: next });
        toast(next ? "Мониторинг тревог включён" : "Мониторинг выключен");
        await refresh();
      } catch (err) { e.target.checked = !next; toast(err.message, true); }
    });

    card.querySelector(".js-alerts-save")?.addEventListener("click", async () => {
      const out = {};
      card.querySelectorAll("[data-alert-key]").forEach((el) => {
        const k = el.dataset.alertKey;
        if (k === "webhookToken" && (!el.value || el.value === "••••")) return;
        if (el.type === "checkbox") out[k] = el.checked;
        else if (el.type === "number") out[k] = Number(el.value || 0);
        else out[k] = el.value;
      });
      try {
        await reqJson("/api/plugins/settings", "POST", { id: "alerts", settings: out });
        toast("Настройки оповещений сохранены");
        await refresh();
      } catch (err) { toast(err.message, true); }
    });

    card.querySelectorAll(".js-alerts-act").forEach((btn) => {
      btn.addEventListener("click", async () => {
        btn.disabled = true;
        try {
          const res = await reqJson("/api/plugins/action", "POST", { id: "alerts", actionId: btn.dataset.act, args: {} });
          if (btn.dataset.act === "check") toast(res.polling ? "Проверяю источники…" : "Готово");
          else if (btn.dataset.act === "ack") toast("Повторы приглушены");
          else if (btn.dataset.act === "reset") toast("Тревога сброшена");
          else toast("Тест: " + btn.textContent);
          await refresh();
        } catch (err) { toast(err.message, true); }
        finally { btn.disabled = false; }
      });
    });

    return card;
  }

  function updateAlertsBanner(plist) {
    const pl = (plist || []).find((p) => p.id === "alerts");
    const alarm = pl && pl.runtime ? pl.runtime.alarm : null;
    const active = Boolean(pl && pl.enabled && alarm && alarm.active);
    document.body.classList.toggle("os-alert-visible", active);
    let el = document.getElementById("osAlertBanner");
    if (!active) {
      if (el) el.remove();
      return;
    }
    if (!el) {
      el = document.createElement("div");
      el.id = "osAlertBanner";
      el.className = "os-alert-banner";
      el.innerHTML = `
        <div class="os-alert-ico">⚠</div>
        <div class="os-alert-text"><strong class="js-ab-title"></strong><span class="js-ab-sub"></span></div>
        <div class="os-alert-btns">
          <button type="button" class="btn btn-sm js-ab-ack">Подтвердить</button>
          <button type="button" class="btn btn-sm js-ab-reset">Сбросить</button>
        </div>`;
      document.body.appendChild(el);
      el.querySelector(".js-ab-ack").addEventListener("click", async () => {
        try { await reqJson("/api/plugins/action", "POST", { id: "alerts", actionId: "ack", args: {} }); await refresh(); } catch (e) { toast(e.message, true); }
      });
      el.querySelector(".js-ab-reset").addEventListener("click", async () => {
        try { await reqJson("/api/plugins/action", "POST", { id: "alerts", actionId: "reset", args: {} }); await refresh(); } catch (e) { toast(e.message, true); }
      });
    }
    el.querySelector(".js-ab-title").textContent = alarm.title || "ТРЕВОГА";
    el.querySelector(".js-ab-sub").textContent = [alarm.place, alarm.detail].filter(Boolean).join(" · ");
    el.classList.toggle("acked", Boolean(alarm.acked));
  }

  function render() {
    if (!dataState) return;
    const plist = Array.isArray(dataState.plugins) ? dataState.plugins : [];
    updateHeaderStats();

    const mount = $("plRootMount");
    if (mount) {
      const activeTag = document.activeElement?.dataset?.dspKey;
      const existingDsp = mount.querySelector('[data-plugin-id="dsp"]');
      const dspPlugin = plist.find((p) => p.uiMode === "dsp" || p.id === "dsp");

      if (dspPlugin && existingDsp) {
        syncDspDomValues(existingDsp, dspPlugin);
      } else {
        mount.replaceChildren();
        if (dspPlugin) mount.appendChild(buildDspStudioCard(dspPlugin));
        if (activeTag) mount.querySelector(`[data-dsp-key="${activeTag}"]`)?.focus();
      }
    }

    const customSec = $("plCustomSection");
    const customGrid = $("plCustomGrid");
    if (customSec && customGrid) {
      const customs = plist.filter((p) => p.id !== "dsp");
      customGrid.replaceChildren();
      customSec.style.display = customs.length ? "block" : "none";
      customs.forEach((p) => {
        if (p.uiMode === "personas" || p.id === "live-personas") {
          customGrid.appendChild(buildPersonaCard(p));
        } else if (p.uiMode === "alerts" || p.id === "alerts") {
          customGrid.appendChild(buildAlertsCard(p));
        } else {
          customGrid.appendChild(buildGenericPluginCard(p));
        }
      });
    }

    if (currentModalPluginId && $("pluginDetailModal")?.style.display === "flex") {
      const updated = plist.find((p) => p.id === currentModalPluginId);
      if (updated) bindDetailModal(updated);
    }
  }

  function bindDetailModal(pl) {
    currentModalPluginId = pl.id;
    $("plModalTitle").textContent = (pl.icon && !pl.icon.startsWith("/") ? pl.icon + " " : "") + (pl.name || pl.id);
    $("plModalBadge").textContent = "v" + (pl.version || "1.0.0");
    $("plModalSub").textContent = `ID: ${pl.id} · Автор: ${pl.author || "Local"}`;
    $("plModalDesc").textContent = pl.description || "";
    $("plModalEnabledSwitch").checked = Boolean(pl.enabled);
    $("btnPlUninstall").style.display = pl.builtin ? "none" : "inline-flex";

    const toolsRow = $("plModalToolsRow");
    toolsRow.replaceChildren();
    (pl.tools || []).forEach((t) => {
      const span = document.createElement("span");
      span.className = "pl-tag tool";
      span.textContent = "Голос: " + t;
      toolsRow.appendChild(span);
    });

    const settingsBox = $("plModalSettingsBox");
    settingsBox.replaceChildren();
    const schema = Array.isArray(pl.settingsSchema) ? pl.settingsSchema : [];
    const curSettings = pl.settings || {};
    $("btnPlSaveSettings").style.display = schema.length ? "inline-flex" : "none";
    if (schema.length) {
      schema.forEach((f) => {
        const row = document.createElement("div");
        row.className = f.type === "bool" ? "form-row toggle-row" : "form-row";
        const lbl = document.createElement("label");
        lbl.textContent = f.label || f.key;
        row.appendChild(lbl);
        const val = curSettings[f.key] ?? f.default ?? "";
        let inp;
        if (f.type === "bool") {
          inp = document.createElement("input");
          inp.type = "checkbox";
          inp.checked = Boolean(val);
        } else {
          inp = document.createElement("input");
          inp.type = f.type === "secret" ? "password" : (f.type === "number" ? "number" : "text");
          inp.value = f.type === "secret" ? "" : String(val);
          if (f.type === "number") {
            if (typeof f.min === "number") inp.min = String(f.min);
            if (typeof f.max === "number") inp.max = String(f.max);
            inp.step = typeof f.step === "number" ? String(f.step) : "1";
          }
        }
        inp.dataset.plSettingKey = f.key;
        inp.dataset.plSettingType = f.type || "string";
        row.appendChild(inp);
        settingsBox.appendChild(row);
      });
    }

    const curve = pl.runtime && Array.isArray(pl.runtime.curve) ? pl.runtime.curve : null;
    if (curve && curve.length) {
      const fmt = (v) => (Number(v) || 0).toFixed(1).replace("-", "−");
      const box = document.createElement("div");
      box.className = "form-row";
      const lbl = document.createElement("label");
      lbl.textContent = "Громкость динамиков: обычная → с плагином (дБ от максимума)";
      const txt = document.createElement("div");
      txt.className = "pl-meta";
      txt.style.lineHeight = "1.6";
      txt.textContent = curve.map((r) => `${r.pct}%: ${fmt(r.stockDb)} → ${fmt(r.pluginDb)}`).join(" · ");
      box.appendChild(lbl);
      box.appendChild(txt);
      settingsBox.appendChild(box);
    }

    const actBox = $("plModalActionsBox");
    actBox.replaceChildren();
    (pl.actions || []).forEach((a) => {
      const btn = document.createElement("button");
      btn.type = "button";
      btn.className = "btn btn-sm btn-accent";
      btn.textContent = a.label || a.id;
      btn.style.marginRight = "6px";
      btn.addEventListener("click", async () => {
        try {
          const out = await reqJson("/api/plugins/action", "POST", { id: pl.id, actionId: a.id, args: {} });
          $("plModalResult").style.display = "block";
          $("plModalResult").textContent = JSON.stringify(out, null, 2);
        } catch (err) {
          $("plModalResult").style.display = "block";
          $("plModalResult").textContent = "Ошибка: " + err.message;
        }
      });
      actBox.appendChild(btn);
    });
  }

  function openDetailModal(pl) {
    if (!pl) return;
    $("plModalResult").style.display = "none";
    bindDetailModal(pl);
    $("pluginDetailModal").style.display = "flex";
  }

  async function refresh(background = false) {
    const request = ++refreshRevision;
    const revision = dspRevision;
    try {
      const [plugins, status] = await Promise.all([
        reqJson("/api/plugins"), reqJson("/api/status").catch(() => null)
      ]);
      if (request !== refreshRevision || revision !== dspRevision || dspBusy || dspPushTimer ||
          (background === true && userIsEditing())) return;
      dataState = plugins;
      setPersonaVoiceContext(status);
      render();
      updateAlertsBanner(Array.isArray(dataState.plugins) ? dataState.plugins : []);
    } catch (err) {
      toast("Ошибка загрузки плагинов: " + err.message, true);
    }
  }

  // The emergency banner is global: update it even when another tab is open.
  async function refreshAlertBannerOnly() {
    try {
      const data = await reqJson("/api/plugins");
      updateAlertsBanner(Array.isArray(data.plugins) ? data.plugins : []);
    } catch {
      /* daemon restarting — keep the last banner state */
    }
  }

  $("btnPluginImportOpen")?.addEventListener("click", () => {
    $("pluginImportModal").style.display = "flex";
  });
  $("btnPlImportClose")?.addEventListener("click", () => { $("pluginImportModal").style.display = "none"; });
  $("btnPlImportCloseFoot")?.addEventListener("click", () => { $("pluginImportModal").style.display = "none"; });
  $("btnPlDetailClose")?.addEventListener("click", () => { $("pluginDetailModal").style.display = "none"; });
  $("btnPlDetailCloseFoot")?.addEventListener("click", () => { $("pluginDetailModal").style.display = "none"; });

  let pluginInstallBusy = false;
  async function installPluginRequest(body) {
    if (pluginInstallBusy) return;
    pluginInstallBusy = true;
    const buttons = [$("btnPlInstallUrl"), $("btnPlInstallJson")].filter(Boolean);
    buttons.forEach((button) => { button.disabled = true; });
    try {
      const r = await reqJson("/api/plugins/install", "POST", body);
      toast("Установлен модуль: " + (r.id || "ok"));
      $("pluginImportModal").style.display = "none";
      await refresh();
    } catch (err) {
      toast(err.message, true);
    } finally {
      pluginInstallBusy = false;
      buttons.forEach((button) => { button.disabled = false; });
    }
  }

  $("btnPlInstallUrl")?.addEventListener("click", async () => {
    const raw = ($("plManifestUrlInput")?.value || "").trim();
    let url;
    try { url = new URL(raw); } catch { return toast("Укажите полный HTTP(S)-адрес plugin.json", true); }
    if (!["http:", "https:"].includes(url.protocol) || url.username || url.password || url.hash) {
      return toast("Нужна HTTP(S)-ссылка без логина, пароля и фрагмента", true);
    }
    await installPluginRequest({ url: url.href });
  });

  $("btnPlInstallJson")?.addEventListener("click", async () => {
    const raw = ($("plCustomJsonInput")?.value || "").trim();
    if (!raw) return toast("Вставьте JSON манифест", true);
    let manifest;
    try { manifest = JSON.parse(raw); } catch { return toast("Некорректный JSON", true); }
    if (!manifest || typeof manifest !== "object" || Array.isArray(manifest)) return toast("Манифест должен быть JSON-объектом", true);
    if (manifest.files && (!Array.isArray(manifest.files) || manifest.files.length)) {
      return toast("Для плагина с дополнительными файлами используйте ссылку на plugin.json", true);
    }
    await installPluginRequest({ manifest });
  });

  $("plModalEnabledSwitch")?.addEventListener("change", async (e) => {
    if (!currentModalPluginId) return;
    const next = e.target.checked;
    try {
      await reqJson("/api/plugins/toggle", "POST", { id: currentModalPluginId, enabled: next });
      await refresh();
    } catch (err) {
      e.target.checked = !next;
      toast(err.message, true);
    }
  });

  $("btnPlSaveSettings")?.addEventListener("click", async () => {
    if (!currentModalPluginId) return;
    const settings = {};
    $("plModalSettingsBox").querySelectorAll("[data-pl-setting-key]").forEach((el) => {
      const k = el.dataset.plSettingKey;
      const t = el.dataset.plSettingType;
      if (t === "bool") settings[k] = el.checked;
      else if (t === "number") settings[k] = Number(el.value || 0);
      else settings[k] = el.value;
    });
    try {
      await reqJson("/api/plugins/settings", "POST", { id: currentModalPluginId, settings });
      toast("Настройки сохранены");
      await refresh();
    } catch (err) {
      toast(err.message, true);
    }
  });

  $("btnPlUninstall")?.addEventListener("click", async () => {
    if (!currentModalPluginId) return;
    if (!confirm("Удалить модуль " + currentModalPluginId + "?")) return;
    try {
      await reqJson("/api/plugins/uninstall", "POST", { id: currentModalPluginId });
      $("pluginDetailModal").style.display = "none";
      toast("Модуль удалён");
      await refresh();
    } catch (err) {
      toast(err.message, true);
    }
  });

  let activeTouchRollback = null;
  document.addEventListener("scroll", () => {
    if (activeTouchRollback) activeTouchRollback();
  }, { capture: true, passive: true });

  // Cancel accidental slider drags and checkbox clicks triggered while scrolling vertically by finger.
  function guardTouchScrollControls(root) {
    if (!root || root.dataset.touchScrollGuarded === "1") return;
    root.dataset.touchScrollGuarded = "1";

    let active = null;
    const blocked = new WeakMap();

    const getBlockedState = (el) => {
      if (!el) return null;
      const st = blocked.get(el);
      if (!st || Date.now() >= st.until) return null;
      return st;
    };

    const resolveControl = (target) => {
      if (!(target instanceof Element)) return null;
      if (target.matches('input[type="range"]')) return { el: target, kind: "range" };
      if (target.matches('input[type="checkbox"]')) return { el: target, kind: "checkbox" };
      const lbl = target.closest("label, .pl-switch");
      if (lbl) {
        let cb = lbl.querySelector('input[type="checkbox"]');
        if (!cb && lbl.htmlFor) cb = document.getElementById(lbl.htmlFor);
        if (cb && cb.type === "checkbox") return { el: cb, label: lbl, kind: "checkbox" };
      }
      return null;
    };

    const restoreSavedState = (st) => {
      if (!st) return;
      const { el, kind, startVal, startChecked, origOutText, outEl, dspCard, origPreset } = st;
      if (kind === "range") {
        if (startVal !== null && el.value !== startVal) el.value = startVal;
        if (outEl && origOutText !== null) outEl.textContent = origOutText;
        if (dspCard && origPreset) {
          dspCard.querySelectorAll(".dsp-presets-bar .seg").forEach((b) => {
            b.classList.toggle("active", b.dataset.dspPreset === origPreset);
          });
        }
      } else if (kind === "checkbox" && startChecked !== null && el.checked !== startChecked) {
        el.checked = startChecked;
      }
    };

    const rollbackActive = () => {
      if (!active || active.gesture === "scroll") return;
      active.gesture = "scroll";
      if (activeTouchRollback === rollbackActive) activeTouchRollback = null;
      const { el, label, kind } = active;
      delete el.dataset.touchPending;
      const until = Date.now() + 450;
      const snapshot = { ...active, until };
      blocked.set(el, snapshot);
      if (label) blocked.set(label, snapshot);
      if (kind === "range") {
        el.dataset.touchScrollUntil = String(until);
      }
      restoreSavedState(snapshot);
    };

    root.addEventListener("touchstart", (e) => {
      if (e.touches.length !== 1) {
        rollbackActive();
        active = null;
        return;
      }
      const ctrl = resolveControl(e.target);
      if (!ctrl || ctrl.el.disabled) {
        active = null;
        if (activeTouchRollback === rollbackActive) activeTouchRollback = null;
        return;
      }
      const t = e.touches[0];
      const el = ctrl.el;
      // Suppress a delayed synthetic click, never the next intentional gesture.
      blocked.delete(el);
      const label = ctrl.label || el.closest("label, .pl-switch");
      if (label) blocked.delete(label);
      const dspCard = el.closest(".dsp-studio-card");
      const outEl = ctrl.kind === "range"
        ? (el.closest(".dsp-row, .form-row")?.querySelector("output")
           || (el.dataset.dspKey ? root.querySelector(`[data-dsp-out="${el.dataset.dspKey}"]`) : null))
        : null;
      active = {
        el,
        label,
        kind: ctrl.kind,
        gesture: "pending",
        startX: t.clientX,
        startY: t.clientY,
        startVal: ctrl.kind === "range" ? el.value : null,
        startChecked: ctrl.kind === "checkbox" ? el.checked : null,
        origOutText: outEl ? outEl.textContent : null,
        outEl,
        dspCard,
        origPreset: dspCard?.querySelector(".dsp-presets-bar .seg.active")?.dataset.dspPreset || null,
      };
      if (ctrl.kind === "range") {
        el.dataset.touchPending = "1";
        delete el.dataset.touchScrollUntil;
      }
      activeTouchRollback = rollbackActive;
    }, { capture: true, passive: true });

    root.addEventListener("touchmove", (e) => {
      if (!active || active.gesture !== "pending" || !e.touches.length) return;
      const t = e.touches[0];
      const dx = Math.abs(t.clientX - active.startX);
      const dy = Math.abs(t.clientY - active.startY);
      if (active.kind === "range") {
        if (dy > 6 && dy > dx * 1.15) {
          rollbackActive();
        } else if (dx >= 7 && dx > dy * 1.15) {
          active.gesture = "slide";
          if (activeTouchRollback === rollbackActive) activeTouchRollback = null;
          delete active.el.dataset.touchPending;
          active.el.dispatchEvent(new Event("input", { bubbles: true }));
        }
      } else if (dy > 7 || Math.hypot(dx, dy) > 10) {
        rollbackActive();
      }
    }, { capture: true, passive: true });

    const finishTouch = (cancelled) => {
      if (!active) return;
      const prev = active;
      active = null;
      if (activeTouchRollback === rollbackActive) activeTouchRollback = null;
      if (cancelled && prev.gesture !== "slide") {
        active = prev;
        rollbackActive();
        active = null;
        return;
      }
      if (prev.kind === "range") {
        delete prev.el.dataset.touchPending;
        if (prev.gesture === "pending" && prev.el.value !== prev.startVal) {
          prev.el.dispatchEvent(new Event("input", { bubbles: true }));
        }
      }
    };

    root.addEventListener("touchend", () => finishTouch(false), { capture: true, passive: true });
    root.addEventListener("touchcancel", () => finishTouch(true), { capture: true, passive: true });

    root.addEventListener("input", (e) => {
      const t = e.target;
      if (active && active.el === t) {
        if (active.gesture === "pending") {
          e.stopImmediatePropagation();
          return;
        }
        if (active.gesture === "scroll") {
          e.stopImmediatePropagation();
          restoreSavedState(active);
          return;
        }
      }
      const st = getBlockedState(t);
      if (st) {
        e.stopImmediatePropagation();
        restoreSavedState(st);
      }
    }, { capture: true });

    root.addEventListener("change", (e) => {
      const t = e.target;
      if (active && active.el === t && active.gesture === "scroll") {
        e.stopImmediatePropagation();
        restoreSavedState(active);
        return;
      }
      const st = getBlockedState(t);
      if (st) {
        e.stopImmediatePropagation();
        restoreSavedState(st);
      }
    }, { capture: true });

    root.addEventListener("click", (e) => {
      const lbl = e.target instanceof Element ? e.target.closest("label, .pl-switch") : null;
      const st = getBlockedState(e.target) || getBlockedState(lbl);
      if (st) {
        e.preventDefault();
        e.stopImmediatePropagation();
        restoreSavedState(st);
      }
    }, { capture: true });
  }

  guardTouchScrollControls(tabEl);
  guardTouchScrollControls($("pluginDetailModal"));

  window.osPlugins = { refresh };
  if (tabEl.classList.contains("active")) refresh();
  else refreshAlertBannerOnly();
  // Live status for alerts/personas; the alarm banner stays global on every tab.
  // Re-rendering the cards wipes whatever is being typed, so a live refresh is skipped
  // while the user edits a field on this tab or has the persona editor open.
  function userIsEditing() {
    if (dspBusy || dspPushTimer || activeTouchRollback || document.querySelector(".pl-persona-modal")) return true;
    const a = document.activeElement;
    return Boolean(a && tabEl.contains(a) && /^(INPUT|TEXTAREA|SELECT)$/.test(a.tagName));
  }
  setInterval(() => {
    if (tabEl.classList.contains("active") && !userIsEditing()) refresh(true);
    else refreshAlertBannerOnly();
  }, 15000);
})();
