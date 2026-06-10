'use strict';
// Crawl autopilot dashboard — vanilla JS, no framework, no build step.
// Polls /state.json (served live from the autopilot debug dir) and re-renders
// only when the document changes. Each panel reads its own top-level key.

const $ = (id) => document.getElementById(id);

let pollTimer = null;
let lastSig = null;        // change-detect signature (turn + reason + active)
let pollMs = 1000;
let lastData = null;       // FEATURE-7: most recent full state.json (for the copy button)

function setConn(state, text) {
  const el = $('conn');
  el.className = 'conn ' + state;
  el.textContent = text;
}

async function tick() {
  try {
    const r = await fetch('/state.json', { cache: 'no-store' });
    const data = await r.json();
    if (data && data._dashboard_error) {
      setConn('waiting', 'waiting for state.json (no handoff yet)');
      return;
    }
    lastData = data;       // FEATURE-7: keep the full doc for the copy-JSON button
    // Re-render only on change.
    const m = data.meta || {};
    const h = data.handoff || {};
    const k = data.kit && data.kit.summary || {};
    const dec = data.decision || {};
    const res = data.resume || {};
    // QA-5: fold the live-data panels (monsters/projection/spawns/resume) into the
    // change-detect signature so a same-turn Ctrl-D refresh that moves only those
    // (turn/reason unchanged) still repaints instead of showing stale panels.
    const pl = data.plan || {};
    const esc2 = data.escape || {};
    const sig = [m.turn, m.seed, h.active, h.reason,
                 (data.history || []).length, dec.why, dec.policy,
                 k.escape_options, k.heal_options,
                 (data.monsters || []).length, (data.projection || []).length,
                 (data.spawns || []).length, res.safe,
                 (res.still_blocking || []).length,
                 pl.next, esc2.stairs_reachable].join('|');   // FEATURE-14
    if (sig !== lastSig) {
      lastSig = sig;
      render(data);
    }
    const ts = new Date().toLocaleTimeString();
    setConn('ok', 'live · turn ' + (m.turn != null ? m.turn : '?') + ' · ' + ts);
  } catch (e) {
    setConn('err', 'fetch error: ' + e.message);
  }
}

function render(d) {
  renderHandoff(d);
  pushTicker(d.decision || null);   // R5 live decision ticker
  renderKit(d.kit || null);
  renderProjection(d.projection || []);
  renderMonsters(d.monsters || [], d.monsters_meta || null);
  renderMemory(d.memory || null);   // R2 out-of-LOS monster memory
  renderSpawns(d.spawns || [], d.spawns_meta || null);
  renderHistory(d.history || []);
  renderRaw(d.raw || {});
  renderPlan(d.plan || null);   // FEATURE-14
}

// R5: client-side decision ticker — state.json carries only the LATEST decision, so we
// accumulate the stream across polls (live mode writes ~1/s while the copilot runs).
const tickerArr = [];
let tickerLastTurn = null;
function pushTicker(dec) {
  if (!dec || !dec.valid || dec.turn === tickerLastTurn) return;
  tickerLastTurn = dec.turn;
  tickerArr.push({ turn: dec.turn, policy: dec.policy, why: dec.why || '' });
  if (tickerArr.length > 8) tickerArr.shift();
  const el = $('ticker');
  if (el) {
    el.innerHTML = tickerArr.slice().reverse()
      .map((t) => '<div class="tick-line"><span class="tick-turn">t' + t.turn + '</span> ' +
                  '<span class="tick-pol">' + esc(t.policy) + '</span> ' + esc(t.why) + '</div>')
      .join('');
  }
}

// ---------- PANEL 1: handoff + state ----------
function renderHandoff(d) {
  const h = d.handoff || {};
  const m = d.meta || {};

  const banner = $('banner');
  if (h.active) {
    banner.className = 'banner running';
    banner.textContent = '● COPILOT RUNNING';
  } else {
    banner.className = 'banner paused';
    const trig = h.trigger ? ' (' + h.trigger + ')' : '';
    banner.textContent = '⏸ PAUSED: ' + (h.reason || 'unknown') + trig;
  }

  // FEATURE-8 sub-banner: while paused, show whether _ap_danger would re-fire on
  // resume — GREEN safe / RED still-blocking. Hidden while the copilot is running.
  const rb = $('resume-banner');
  if (rb) {
    const r = d.resume;
    if (h.active || !r) {
      rb.hidden = true;
    } else {
      rb.hidden = false;
      const at = r.evaluated_at_turn != null ? ' (re-eval @ turn ' + r.evaluated_at_turn + ')' : '';
      if (r.safe) {
        rb.className = 'resume-banner safe';
        rb.textContent = '✓ SAFE TO RESUME — press Ctrl-A' + at;
      } else {
        rb.className = 'resume-banner blocking';
        const list = (r.still_blocking || []).join('; ') || 'unknown';
        rb.textContent = '⚠ STILL BLOCKING: ' + list + at;
      }
    }
  }

  // QA-6: `ts` dropped -- it was just num_turns again (not a wall-clock timestamp) and
  // duplicated `turn`. The live clock is shown in the connection status line.
  $('meta').innerHTML = [
    field('place', m.place), field('turn', m.turn),
    field('seed', m.seed),
  ].join('');

  // HP bar, color-coded by pct.
  const pct = m.hp_pct != null ? m.hp_pct : 0;
  const bar = $('hpbar');
  bar.style.width = Math.max(0, Math.min(100, pct)) + '%';
  bar.className = 'hpbar ' + (pct <= 40 ? 'crit' : pct <= 70 ? 'warn' : 'ok');
  $('hp-label').textContent =
    'HP ' + (m.hp != null ? m.hp : '?') + ' / ' + (m.mhp != null ? m.mhp : '?') + '  (' + pct + '%)';

  // Status chips — only the true flags.
  const sf = h.status_flags || {};
  const chips = $('status-chips');
  chips.innerHTML = '';
  const flags = ['mesmerised', 'confused', 'paralysed', 'petrifying', 'berserk', 'slowed', 'poisoned'];
  const active = flags.filter((f) => sf[f]);
  if (sf.code) chips.appendChild(chip('code: ' + sf.code, 'code'));
  active.forEach((f) => chips.appendChild(chip(f, 'bad')));
  // FEATURE-10: poison-survival projection + corrosion amount (the engine values the
  // poison/corrosion handoff thresholds read). Shown whenever the affliction is present.
  if (sf.poisoned && sf.poison_survival != null) {
    const loss = (m.hp != null) ? (m.hp - sf.poison_survival) : null;
    const txt = 'poison survival ' + sf.poison_survival +
      (loss != null ? ' (−' + loss + ' HP)' : '');
    chips.appendChild(chip(txt, 'bad'));
  }
  if (sf.corrosion) chips.appendChild(chip('corrosion ' + sf.corrosion, 'bad'));
  if (!active.length && !sf.code) chips.appendChild(chip('no afflictions', 'muted'));

  // FEATURE-14: escape feasibility — can we reach the nearest up-stair before the fastest
  // LOS pursuer catches us? Shown only when something is chasing (a pursuer is present).
  const eb = $('escape');
  if (eb) {
    const e = d.escape;
    const fp = e && e.fastest_pursuer;
    if (!e || !fp) {
      eb.hidden = true;
    } else {
      eb.hidden = false;
      const dist = (e.nearest_upstair_dist != null) ? e.nearest_upstair_dist + ' tiles' : 'no up-stair seen';
      eb.className = 'escape-line ' + (e.stairs_reachable ? 'safe' : 'blocking');
      eb.innerHTML = (e.stairs_reachable ? '✓ escape: ' : '⚠ escape: ') +
        'up-stair ' + esc(String(dist)) +
        ' · fastest pursuer ' + esc(String(fp.name)) +
        (fp.faster ? ' <span class="tag scary">faster</span>' : ' (slower)') +
        ' · ' + (e.stairs_reachable ? 'reachable before contact' : 'CANNOT outrun');
    }
  }

  // FEATURE-14: invis intel — last-sensed invisible-hostile direction/distance (+ Sigmund
  // guess). Shown only when an invisible foe is sensed (the AP_HANDOFF_INVIS context).
  const ib = $('invis');
  if (ib) {
    const iv = h.invis;
    if (!iv || !iv.sensed) {
      ib.hidden = true;
    } else {
      ib.hidden = false;
      ib.className = 'invis-line blocking';
      ib.innerHTML = '👻 invisible foe last sensed: <b>' + esc(String(iv.dir)) + '</b>, ' +
        esc(String(iv.dist)) + ' tile' + (iv.dist === 1 ? '' : 's') +
        (iv.likely_sigmund ? ' <span class="tag scary">likely Sigmund</span>' : '');
    }
  }

  // Threats.
  const t = h.threats_summary || {};
  const tdiv = $('threats');
  if (t.n != null) {
    const list = (t.nearest_list || []).map((s) => '<span class="threat">' + esc(s) + '</span>').join(' ');
    tdiv.innerHTML =
      '<div class="threats-head">threats: <b>' + t.n + '</b>' +
      ' · adj ' + (t.adjacent || 0) + ' · nearest ' + (t.nearest || 0) +
      ' · max ' + (t.max_threat || 0) + ' · sum ' + (t.sum_threat || 0) + '</div>' +
      '<div class="threats-list">' + (list || '<span class="muted">none</span>') + '</div>';
  } else {
    tdiv.innerHTML = '<span class="muted">no threat data</span>';
  }

  // FEATURE-7: the copilot's current/last decision, from the structured "decision" key
  // (replaces the old verbatim latest.txt scrape). policy / why / command / turn.
  const dec = d.decision || {};
  const dbox = $('decision');
  if (dbox) {
    if (dec.valid) {
      dbox.innerHTML =
        field('policy', dec.policy) +
        field('command', dec.command) +
        field('turn', dec.turn) +
        '<div class="dec-why">' + (dec.why ? esc(dec.why) : '<span class="muted">(no reason recorded)</span>') + '</div>';
    } else {
      dbox.innerHTML = '<span class="muted">no decision recorded yet</span>';
    }
  }
}

// ---------- PANEL 2: escape kit / consumables (FEATURE-9) ----------
// The survival resources the player has to respond with at a handoff, computed by the
// autopilot (_ap_kit_json) at handoff/Ctrl-D. A readiness line (GREEN if has_emergency,
// else RED) over grouped Heal / Escape / Buff / Wands / Unidentified rows with counts.
function renderKit(kit) {
  const rl = $('kit-readiness');
  const root = $('kit');
  root.innerHTML = '';
  if (!kit || !kit.summary) {
    rl.className = 'kit-readiness';
    rl.textContent = 'no kit data';
    return;
  }
  const s = kit.summary;
  rl.className = 'kit-readiness ' + (s.has_emergency ? 'safe' : 'blocking');
  rl.textContent = (s.has_emergency ? '✓ ' : '⚠ ') +
    (s.escape_options || 0) + ' escape option' + ((s.escape_options === 1) ? '' : 's') +
    ' · ' + (s.heal_options || 0) + ' heal' +
    ' · teleport: ' + (s.has_teleport ? 'yes' : 'no') +
    (s.has_emergency ? '' : ' · NO EMERGENCY KIT');

  const heal = kit.heal || {}, esq = kit.escape || {}, buff = kit.buff || {};
  const unid = kit.unidentified || {}, wands = kit.other_wands || [];

  // count-pair rows; only non-zero entries shown, with a muted "none" fallback per group.
  const grp = (title, pairs) => {
    const items = pairs.filter((p) => Number(p[1]) > 0);
    const body = items.length
      ? items.map((p) => '<span class="kit-item"><span class="kit-n">' + Number(p[1]) +
          '</span> ' + esc(p[0]) + '</span>').join(' ')
      : '<span class="muted">none</span>';
    return '<div class="kit-grp"><span class="kit-grp-t">' + esc(title) + '</span>' + body + '</div>';
  };

  let html = '';
  html += grp('Heal', [['heal wounds', heal.heal_wounds], ['curing', heal.curing]]);
  html += grp('Escape', [['teleport', esq.teleport], ['blink', esq.blink],
                         ['fog', esq.fog], ['fear', esq.fear], ['escape wand', esq.wand]]);
  html += grp('Buff', [['haste', buff.haste], ['might', buff.might], ['berserk', buff.berserk]]);

  // Wands: one item per wand (name + charges); flag escape wands.
  const wbody = wands.length
    ? wands.map((w) => '<span class="kit-item' + (w.escape ? ' kit-esc' : '') + '">' +
        esc(String(w.name)) + ' <span class="kit-ch">(' + (w.charges != null ? w.charges : '?') +
        ')</span></span>').join(' ')
    : '<span class="muted">none</span>';
  html += '<div class="kit-grp"><span class="kit-grp-t">Wands</span>' + wbody + '</div>';

  html += grp('Unidentified', [['potions', unid.potions], ['scrolls', unid.scrolls]]);
  root.innerHTML = html;
}

// ---------- PANEL 3: gear / skill projection ----------
// FEATURE-8: ONE unified table for ALL domains (skills + every gear slot). Subsection
// header rows separate the domains, but the single <table> + fixed colgroup keep every
// column position/width identical so the whole section reads as one aligned table.
// Same highlight idiom in every subsection: winner row gets ➜ + would-train/wear/wield
// badge + accent tint; the worn/trained row gets a ● prefix + subtle tint (no "[worn]"
// text). Strictly-dominated duplicate rows are filtered out (filterDominated).
function renderProjection(proj) {
  const root = $('proj-tables');
  root.innerHTML = '';
  if (!proj.length) {
    root.innerHTML = '<div class="muted">no projection data</div>';
    return;
  }

  const tbl = document.createElement('table');
  tbl.className = 'proj gearproj';
  tbl.innerHTML =
    '<colgroup><col class="c-name"><col class="c-loc"><col class="c-num">' +
    '<col class="c-num"><col class="c-num"><col class="c-mark"></colgroup>' +
    '<thead><tr><th>name</th><th>loc</th><th class="num">dieR</th>' +
    '<th class="num">killR</th><th class="num">score</th><th>mark</th></tr></thead>';
  const tb = document.createElement('tbody');

  proj.forEach((dom) => {
    // subsection header row (spans the data columns; domain name + metric).
    const head = document.createElement('tr');
    head.className = 'dom-head';
    const metric = dom.metric ? '<span class="dom-yard">' + esc(dom.metric) + '</span>' : '';
    head.innerHTML =
      '<td colspan="6"><span class="dom-name">' + esc(dom.domain) + '</span>' + metric + '</td>';
    tb.appendChild(head);

    const rows = filterDominated(dom.rows || []);
    if (!rows.length) {
      const e = document.createElement('tr');
      e.innerHTML = '<td colspan="6" class="muted dom-empty">no candidates</td>';
      tb.appendChild(e);
      return;
    }
    rows.forEach((r) => {
      const tr = document.createElement('tr');
      const acted = r.mark && r.mark.indexOf('would_') === 0;
      let prefix = '';
      if (acted) { tr.className = 'acted'; prefix = '<span class="row-arrow">➜</span>'; }
      else if (r.worn || r.mark === 'worn') { tr.className = 'worn'; prefix = '<span class="row-pin">●</span>'; }
      if (!r.ided) tr.classList.add('unid');
      // FEATURE-11: weapon-brand suitability chip (distortion excluded / holy x0.05 here / …).
      const ego = r.ego_note
        ? ' <span class="tag ego' + (/excluded/.test(r.ego_note) ? ' ego-excl' : '') + '">'
            + esc(r.ego_note) + '</span>'
        : '';
      tr.innerHTML =
        '<td>' + prefix + esc(r.name)
          + (r.ided ? '' : ' <span class="tag">unid</span>') + ego + '</td>' +
        '<td class="loc">' + esc(r.loc || '') + '</td>' +
        '<td class="num">' + num(r.dieR) + '</td>' +
        '<td class="num">' + num(r.killR) + '</td>' +
        '<td class="num">' + num(r.score) + '</td>' +
        '<td>' + markLabel(r.mark, r.worn) + '</td>';
      tb.appendChild(tr);
    });
  });

  tbl.appendChild(tb);
  root.appendChild(tbl);
}

// FEATURE-8 dominated-row filter. Drop a candidate strictly inferior to a KNOWN/worn
// item of the SAME base type + brand: same base (the name with the leading enchant
// stripped, so the " of <ego>" suffix stays part of the base — a different/extra ego is
// a different base and is NOT dominated), strictly lower enchant. Never drops the worn
// row, the acted winner, or unidentified rows (their true stats are unknown). Done in
// the dashboard layer so the C++ state.json stays complete.
function parseEnch(name) {
  const m = /^([+-]\d+)\s+(.+)$/.exec(String(name || ''));
  if (!m) return null;                 // no enchant prefix (skills, rings, unid blobs)
  return { ench: parseInt(m[1], 10), base: m[2].trim() };
}
function filterDominated(rows) {
  // dominators = identified rows that carry an enchant + base (worn rows included).
  const doms = rows.map((r) => parseEnch(r.name));
  return rows.filter((r, i) => {
    if (r.worn || r.mark === 'worn') return true;            // keep the worn row
    if (r.mark && r.mark.indexOf('would_') === 0) return true; // keep the winner
    if (r.ided === false) return true;                        // unid: stats unknown
    const c = doms[i];
    if (!c) return true;
    return !rows.some((o, j) => {
      if (j === i) return false;
      if (o.ided === false) return false;                     // unknowns can't dominate
      const d = doms[j];
      return d && d.base === c.base && d.ench > c.ench;       // same base, higher enchant
    });
  });
}

function markLabel(mark) {
  if (mark === 'would_train') return '<span class="mk train">would train</span>';
  if (mark === 'would_wear') return '<span class="mk wear">would wear</span>';
  if (mark === 'would_wield') return '<span class="mk wield">would wield</span>';
  return '';   // FEATURE-8: worn/trained conveyed by the ● prefix + row tint, no label
}

// ---------- PANEL 4: per-monster fight projection (FEATURE-4) ----------
// One row per hostile in LOS, already ordered most-dangerous-first by the autopilot
// fight model. Verdict cell is color-coded (green win / yellow risky / red lose);
// the unique row is bolded. Empty -> the FEATURE-4 placeholder.
function renderMonsters(arr, meta) {
  const root = $('monsters');
  root.innerHTML = '';
  if (!arr || !arr.length) {
    root.innerHTML = '<div class="muted">no data (FEATURE-4 placeholder)</div>';
    return;
  }
  // FEATURE-6: LOS-aggregate header -- "vs what is in front of me NOW": total turns to
  // clear ALL hostiles vs turns to die against their combined incoming DPR.
  if (meta) {
    const hdr = document.createElement('div');
    hdr.className = 'mons-agg';
    const die = (meta.dieR === 'inf') ? '∞' : num(meta.dieR);
    hdr.innerHTML =
      '<span class="agg-lbl">LOS aggregate (' + esc(String(meta.count)) + '):</span> ' +
      'clear-all <b>' + num(meta.killR) + '</b> rounds · ' +
      'die in <b>' + die + '</b> rounds · ' +
      'incoming <b>' + num(meta.total_incoming_dpr) + '</b> DPR · ' +
      'our <b>' + num(meta.total_our_dpr) + '</b> DPR';
    root.appendChild(hdr);
    // FEATURE-12: simultaneous-attacker geometry -- attackers reaching us HERE vs the best
    // reachable nearby tile (and its direction). Justifies a reposition / handoff.
    if (meta.attackers_here != null) {
      const ah = document.createElement('div');
      ah.className = 'mons-agg';
      let s = 'attackers here <b>' + esc(String(meta.attackers_here)) + '</b>';
      if (meta.attackers_best_nearby != null) {
        s += ' · best nearby <b>' + esc(String(meta.attackers_best_nearby)) + '</b>';
        const dir = meta.attackers_best_dir;
        if (dir && dir !== 'here' && meta.attackers_best_nearby < meta.attackers_here)
          s += ' (' + esc(String(dir)) + ')';
      }
      ah.innerHTML = s;
      root.appendChild(ah);
    }
    // FEATURE-10: aggregate resist-gap warning -- "⚠ unresisted fire in LOS".
    if (meta.resist_gaps && meta.resist_gaps.length) {
      const w = document.createElement('div');
      w.className = 'mons-agg resist-gap-warn';
      w.innerHTML = meta.resist_gaps
        .map((g) => '<span class="tag scary">⚠ unresisted ' + esc(g) + ' in LOS</span>')
        .join(' ');
      root.appendChild(w);
    }
  }
  const tbl = document.createElement('table');
  tbl.className = 'proj mons';
  tbl.innerHTML =
    '<thead><tr><th>name</th><th class="num">dist</th><th class="num">HD</th>' +
    '<th class="num">our DPR</th><th class="num">inc DPR</th>' +
    '<th class="num">TTK</th><th class="num">TTD</th><th>verdict</th></tr></thead>';
  const tb = document.createElement('tbody');
  arr.forEach((mo) => {
    const tr = document.createElement('tr');
    if (mo.unique) tr.className = 'mon-unique';
    const tags = [];
    if (mo.unique) tags.push('unique');
    if (mo.ranged) tags.push('ranged');
    // FEATURE-14: "faster" gets its own chip below, so drop it from the generic flags tag.
    const flagsRest = (mo.flags || '').split(' ').filter((f) => f && f !== 'faster').join(' ');
    if (flagsRest) tags.push(flagsRest);
    const tagHtml = tags.length ? ' <span class="tag">' + esc(tags.join(' ')) + '</span>' : '';
    // FEATURE-9: scary-monster amplification reason (rF gap / out-of-depth / ...).
    const scaryHtml = mo.scary_reason
      ? ' <span class="tag scary">⚠ ' + esc(mo.scary_reason) + '</span>' : '';
    // FEATURE-10: per-monster resist-gap chip (under-resisted element it deals).
    const gapHtml = mo.resist_gap
      ? ' <span class="tag scary">⚠ ' + esc(mo.resist_gap) + ' gap</span>' : '';
    // FEATURE-14: "faster" chip — this foe moves more often than us (can't be outrun).
    const fastHtml = mo.faster
      ? ' <span class="tag scary">faster</span>' : '';
    const v = String(mo.verdict || '');
    const vcls = v === 'win' ? 'v-win' : v === 'lose' ? 'v-lose' : 'v-risky';
    tr.innerHTML =
      '<td>' + esc(mo.name) + tagHtml + scaryHtml + gapHtml + fastHtml + '</td>' +
      '<td class="num">' + esc(String(mo.dist)) + '</td>' +
      '<td class="num">' + esc(String(mo.hd)) + '</td>' +
      '<td class="num">' + num(mo.our_dpr) + '</td>' +
      '<td class="num">' + num(mo.incoming_dpr) + '</td>' +
      '<td class="num">' + esc(String(mo.turns_to_kill)) + '</td>' +
      '<td class="num">' + esc(String(mo.turns_to_die)) + '</td>' +
      '<td class="verdict ' + vcls + '">' + esc(v) + '</td>';
    tb.appendChild(tr);
  });
  tbl.appendChild(tb);
  root.appendChild(tbl);
}


// ---------- PANEL 4b: remembered (out of sight) monsters — R2 ----------
function renderMemory(mem) {
  const el = $('memory');
  if (!mem || mem.enabled === false) { el.innerHTML = '<div class="empty">memory disabled</div>'; return; }
  const rows = mem.here || [];
  const elsewhere = mem.elsewhere || [];
  let html = '';
  if (!rows.length) {
    html += '<div class="empty">nothing remembered out of sight on this level</div>';
  } else {
    html += '<table class="mons"><thead><tr><th>name</th><th>seen</th><th>dist</th><th>HD</th><th>inc DPR</th><th>flags</th></tr></thead><tbody>';
    rows.forEach((e) => {
      const flags = [e.unique ? 'unique' : '', e.caster ? 'caster' : '', e.nasty ? 'nasty' : '', e.ranged ? 'ranged' : '']
        .filter(Boolean).map((f) => '<span class="tag' + (f === 'unique' || f === 'caster' || f === 'nasty' ? ' scary' : '') + '">' + f + '</span>').join(' ');
      const hot = Number(e.ago) <= Number(mem.window) ? ' class="mem-hot"' : '';
      html += '<tr' + hot + '><td>' + esc(e.name) + '</td><td>' + Number(e.ago) + 't ago</td><td>' +
        Number(e.dist) + '</td><td>' + Number(e.hd) + '</td><td>' + esc(String(e.incoming_dpr)) + '</td><td>' + flags + '</td></tr>';
    });
    html += '</tbody></table>';
  }
  if (elsewhere.length) {
    html += '<div class="mem-elsewhere">elsewhere: ' + elsewhere
      .map((l) => esc(l.level) + ' × ' + Number(l.count)).join(' · ') + '</div>';
  }
  el.innerHTML = html;
}

// ---------- PANEL 5: branch spawn table (FEATURE-5) ----------
// Monsters that can spawn at the current branch:depth, sourced from the engine
// population tables (mon-pick spawn_weights_at), ordered most-likely-first. Weight
// is the engine's depth-scaled, normalized selection chance (%), drawn as a bar.
// Band is the [min,max] branch-depth window the monster appears in; HD a cheap
// difficulty hint. Empty -> the FEATURE-5 placeholder.
function renderSpawns(arr, meta) {
  const root = $('spawns');
  root.innerHTML = '';
  if (!arr || !arr.length) {
    root.innerHTML = '<div class="muted">no data (FEATURE-5 placeholder)</div>';
    return;
  }
  if (meta) {
    const note = document.createElement('div');
    note.className = 'muted spawns-note';
    let t = (meta.total != null ? meta.total : arr.length) + ' types';
    if (meta.truncated) t += ' (showing top ' + (meta.cap || arr.length) + ')';
    if (meta.weighting) t += ' · ' + meta.weighting;
    note.textContent = t;
    root.appendChild(note);
  }
  const tbl = document.createElement('table');
  tbl.className = 'proj spawns';
  tbl.innerHTML =
    '<thead><tr><th>name</th><th class="num">HD</th>' +
    '<th class="num">weight%</th><th>chance</th><th class="num">band</th></tr></thead>';
  const tb = document.createElement('tbody');
  const maxW = arr.reduce((m, o) => Math.max(m, Number(o.weight) || 0), 0) || 1;
  arr.forEach((o) => {
    const w = Number(o.weight) || 0;
    const pct = (w / maxW) * 100;
    const band = (o.min_depth != null && o.max_depth != null)
      ? (o.min_depth + '–' + o.max_depth) : '';
    const tr = document.createElement('tr');
    tr.innerHTML =
      '<td>' + esc(String(o.name)) + '</td>' +
      '<td class="num">' + esc(String(o.hd != null ? o.hd : '')) + '</td>' +
      '<td class="num">' + esc(w.toFixed(1)) + '</td>' +
      '<td class="bar-cell"><span class="bar" style="width:' + pct.toFixed(1) + '%"></span></td>' +
      '<td class="num">' + esc(band) + '</td>';
    tb.appendChild(tr);
  });
  tbl.appendChild(tb);
  root.appendChild(tbl);
}

// ---------- PANEL 6: handoff history (FEATURE-7) ----------
// Session timeline of every copilot pause, newest-on-top (the autopilot serializes
// history[] most-recent-first). Compact table: # / turn / place / reason (trigger chip)
// / HP / top threat. The trigger chip is color-coded per AP_HANDOFF_* family. Persists
// across reload via you.props, so this is the whole session's pause log. Empty -> hint.
const TRIGGER_CLASS = {
  AP_HANDOFF_UNIQUE: 'tg-unique',
  AP_HANDOFF_CASTER: 'tg-caster',
  AP_HANDOFF_HP_PCT: 'tg-hp',
  AP_HANDOFF_THREAT: 'tg-threat',
  AP_HANDOFF_NASTY: 'tg-nasty',
  AP_HANDOFF_STATUS: 'tg-status',
  AP_HANDOFF_STUCK: 'tg-stuck',
};
function renderHistory(arr) {
  const root = $('history');
  root.innerHTML = '';
  if (!arr || !arr.length) {
    root.innerHTML = '<div class="muted">no handoffs yet</div>';
    return;
  }
  const note = document.createElement('div');
  note.className = 'muted hist-note';
  note.textContent = arr.length + ' handoff' + (arr.length === 1 ? '' : 's') + ' this session (newest first)';
  root.appendChild(note);

  const tbl = document.createElement('table');
  tbl.className = 'proj hist';
  tbl.innerHTML =
    '<thead><tr><th class="num">#</th><th class="num">turn</th><th>place</th>' +
    '<th>reason</th><th>trigger</th><th class="num">HP</th><th>top threat</th></tr></thead>';
  const tb = document.createElement('tbody');
  arr.forEach((r, i) => {
    const tr = document.createElement('tr');
    const n = arr.length - i;               // # counts down: newest = highest index
    const tg = String(r.trigger || '');
    const tgShort = tg.replace(/^AP_HANDOFF_/, '') || '—';
    const tgCls = TRIGGER_CLASS[tg] || 'tg-other';
    const pct = r.hp_pct != null ? r.hp_pct : 0;
    const hpCls = pct <= 40 ? 'v-lose' : pct <= 70 ? 'v-risky' : 'v-win';
    tr.innerHTML =
      '<td class="num">' + n + '</td>' +
      '<td class="num">' + esc(String(r.turn != null ? r.turn : '')) + '</td>' +
      '<td>' + esc(r.place || '') + '</td>' +
      '<td class="hist-reason">' + esc(r.reason || '') + '</td>' +
      '<td><span class="tg ' + tgCls + '">' + esc(tgShort) + '</span></td>' +
      '<td class="num ' + hpCls + '">' + esc(String(r.hp != null ? r.hp : '?')) +
        '/' + esc(String(r.mhp != null ? r.mhp : '?')) + ' (' + pct + '%)</td>' +
      '<td>' + esc(r.top_threat || '—') + '</td>';
    tb.appendChild(tr);
  });
  tbl.appendChild(tb);
  root.appendChild(tbl);
}

// ---------- generic graceful list (forward-compatible) ----------
function renderList(id, arr, feature) {
  const root = $(id);
  root.innerHTML = '';
  if (!arr || !arr.length) {
    root.innerHTML = '<div class="muted">no data (' + feature + ' placeholder)</div>';
    return;
  }
  // Forward-compatible: render whatever keys the objects carry.
  const cols = Object.keys(arr[0]);
  const tbl = document.createElement('table');
  tbl.className = 'proj';
  tbl.innerHTML = '<thead><tr>' + cols.map((c) => '<th>' + esc(c) + '</th>').join('') + '</tr></thead>';
  const tb = document.createElement('tbody');
  arr.forEach((o) => {
    tb.innerHTML += '<tr>' + cols.map((c) => '<td>' + esc(String(o[c])) + '</td>').join('') + '</tr>';
  });
  tbl.appendChild(tb);
  root.appendChild(tbl);
}

// ---------- PANEL 7: raw vars ----------
function renderRaw(raw) {
  const root = $('raw');
  root.innerHTML = '';
  const sections = ['config', 'nav'];   // FEATURE-7: decision moved to top-level "decision" key
  sections.forEach((k) => {
    if (!(k in raw)) return;
    const det = document.createElement('details');
    det.open = (k === 'config');
    const sum = document.createElement('summary');
    sum.textContent = k;
    det.appendChild(sum);
    if (k === 'config' && raw.config && typeof Object.values(raw.config)[0] === 'object') {
      // R6: registry-shaped config {name: {value,set,desc}} -> readable table;
      // env-set knobs highlighted.
      const tbl = document.createElement('table');
      tbl.className = 'mons knobs';
      tbl.innerHTML = '<thead><tr><th>knob</th><th>value</th><th>desc</th></tr></thead>';
      const tb = document.createElement('tbody');
      Object.keys(raw.config).forEach((name) => {
        const e = raw.config[name] || {};
        const tr = document.createElement('tr');
        if (e.set) tr.className = 'knob-set';
        tr.innerHTML = '<td>' + esc(name) + '</td><td>' + esc(String(e.value ?? '')) +
                       (e.set ? ' <span class="tag">env</span>' : '') + '</td><td>' + esc(e.desc || '') + '</td>';
        tb.appendChild(tr);
      });
      tbl.appendChild(tb);
      det.appendChild(tbl);
    } else {
      const pre = document.createElement('pre');
      pre.className = 'raw-json';
      pre.textContent = JSON.stringify(raw[k], null, 2);
      det.appendChild(pre);
    }
    root.appendChild(det);
  });
  // Any extra keys we didn't anticipate.
  Object.keys(raw).filter((k) => sections.indexOf(k) < 0).forEach((k) => {
    const det = document.createElement('details');
    const sum = document.createElement('summary');
    sum.textContent = k;
    det.appendChild(sum);
    const pre = document.createElement('pre');
    pre.className = 'raw-json';
    pre.textContent = JSON.stringify(raw[k], null, 2);
    det.appendChild(pre);
    root.appendChild(det);
  });
  if (!root.children.length) root.innerHTML = '<div class="muted">no raw data</div>';
}

// ---------- PANEL 8: strategic plan (FEATURE-14) ----------
// The copilot's READ-ONLY strategic recommendation (qw goal ladder + ready-for-lair gate).
// Top line = recommended next destination + why; a ready-for-lair verdict line; then the
// milestone ladder with ✓ done / found / unknown ticks. Advisory only — the player drives.
function renderPlan(plan) {
  const nx = $('plan-next'), lr = $('plan-lair'), ld = $('plan-ladder');
  if (!nx) return;
  if (!plan || !plan.next) {
    nx.className = 'plan-next';
    nx.textContent = 'no plan data';
    if (lr) lr.innerHTML = '';
    if (ld) ld.innerHTML = '';
    return;
  }
  const cur = plan.current || {};
  const curTxt = cur.place
    ? ' <span class="muted">(at ' + esc(cur.place) + (cur.cleared ? ', cleared' : ', exploring') + ')</span>'
    : '';
  nx.className = 'plan-next';
  nx.innerHTML = '➜ <b>' + esc(String(plan.next)) + '</b>' + curTxt +
    '<div class="plan-why">' + (plan.why ? esc(plan.why) : '') + '</div>';

  // ready-for-lair verdict + reasons.
  if (lr) {
    const r = plan.ready_for_lair;
    if (!r) { lr.innerHTML = ''; }
    else {
      lr.className = 'plan-lair ' + (r.verdict ? 'safe' : 'blocking');
      const reasons = (r.reasons || []).map((s) => esc(s)).join(' · ');
      lr.innerHTML = (r.verdict ? '✓ ready for Lair' : '⚠ not yet ready for Lair') +
        (reasons ? ' <span class="plan-reasons">(' + reasons + ')</span>' : '');
    }
  }

  // milestone ladder with done / found ticks.
  if (ld) {
    const items = (plan.ladder || []).map((e) => {
      let cls = 'plan-step', tick;
      if (e.done) { cls += ' done'; tick = '✓'; }
      else if (e.known === false || (e.found === false && e.dest !== 'D:1-11' && e.dest !== 'D:12+')) {
        cls += ' unknown'; tick = '?';
      } else { cls += ' pending'; tick = '○'; }
      const foundTxt = (e.found === false && tick === '?') ? ' <span class="muted">(not found)</span>' : '';
      return '<div class="' + cls + '"><span class="plan-tick">' + tick + '</span> ' +
        esc(String(e.dest)) + foundTxt + '</div>';
    }).join('');
    ld.innerHTML = items || '<span class="muted">no ladder</span>';
  }
}

// ---------- helpers ----------
function field(k, v) {
  return '<span class="kv"><span class="k">' + esc(k) + '</span>' +
    '<span class="v">' + esc(v == null ? '—' : String(v)) + '</span></span>';
}
function chip(text, cls) {
  const s = document.createElement('span');
  s.className = 'chip ' + (cls || '');
  s.textContent = text;
  return s;
}
function num(v) {
  if (v == null || v === '') return '—';
  const n = Number(v);
  if (!isFinite(n)) return esc(String(v));
  return (Math.round(n * 100) / 100).toString();
}
function esc(s) {
  return String(s).replace(/[&<>"']/g, (c) =>
    ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));
}

// ---------- copy-JSON button (FEATURE-7) ----------
// Copies the ENTIRE current state.json (pretty-printed) to the clipboard so it can be
// pasted into Claude for a bug report. navigator.clipboard with a textarea fallback.
function copyState() {
  const btn = $('copy-json');
  if (!btn) return;
  if (!lastData) { flashBtn(btn, 'no data yet', false); return; }
  const text = JSON.stringify(lastData, null, 2);
  const done = (ok) => flashBtn(btn, ok ? 'copied ✓' : 'copy failed', ok);
  if (navigator.clipboard && navigator.clipboard.writeText) {
    navigator.clipboard.writeText(text).then(() => done(true), () => fallbackCopy(text, done));
  } else {
    fallbackCopy(text, done);
  }
}
function fallbackCopy(text, done) {
  try {
    const ta = document.createElement('textarea');
    ta.value = text;
    ta.style.position = 'fixed';
    ta.style.opacity = '0';
    document.body.appendChild(ta);
    ta.focus();
    ta.select();
    const ok = document.execCommand('copy');
    document.body.removeChild(ta);
    done(ok);
  } catch (e) {
    done(false);
  }
}
function flashBtn(btn, msg, ok) {
  const orig = btn.dataset.label || btn.textContent;
  btn.dataset.label = orig;
  btn.textContent = msg;
  btn.classList.toggle('ok', !!ok);
  btn.classList.toggle('err', !ok);
  setTimeout(() => {
    btn.textContent = btn.dataset.label;
    btn.classList.remove('ok', 'err');
  }, 1400);
}

// ---------- boot ----------
function startPolling() {
  if (pollTimer) clearInterval(pollTimer);
  tick();
  pollTimer = setInterval(tick, pollMs);
}
$('poll-int').addEventListener('change', (e) => {
  pollMs = parseInt(e.target.value, 10) || 1000;
  startPolling();
});
const copyBtn = $('copy-json');
if (copyBtn) copyBtn.addEventListener('click', copyState);
startPolling();
