"""graphify-out/graph.html -> graphify-out/live_graph.html: the same project graph, lit up by what a running game is doing.

A converted game (runtime/platform_aurora.cpp, live_start) writes graphify-out/live_state.js four times a second: the
host (HLE) functions the game called since the last update, the last GX call, frame/fps, and where every guest thread is.
This page re-loads that file (a <script> tag, which works from file:// without a server), colours the called functions
on the graph (hotter = called more), outlines the last one, and lists everything in a side panel.  "Freeze" stops
updating so the moment a game stalls can be studied; "Follow" keeps the busiest function centred.

Nodes are coloured by subsystem (graphics, boot/OS, audio...) with a key in the side panel (ORG below).

usage: python make_live_graph.py [graphify-out folder]   (default: ./graphify-out)"""
import os, sys

LIVE = r'''
<div id="gc2pc-live" style="position:fixed;bottom:10px;left:10px;width:330px;max-height:70vh;overflow:auto;z-index:9999;
 background:rgba(20,22,28,.94);color:#e8e8e8;font:12px/1.35 system-ui,Segoe UI,sans-serif;border:1px solid #444;border-radius:8px;padding:10px">
 <div style="display:flex;justify-content:space-between;align-items:center;gap:6px">
  <b style="font-size:13px">Live game view</b>
  <span><label><input type="checkbox" id="lv-follow"> Follow</label>
  <button id="lv-freeze" style="margin-left:6px">Freeze</button></span>
 </div>
 <div id="lv-status" style="margin:6px 0;color:#aaa">Waiting for a game... (start a converted game; it writes live_state.js here)</div>
 <div id="lv-body"></div>
</div>
<script>
(function () {
  const POLL_MS = 400;
  const byName = {};                       // "dvdreadprio" -> [node ids]
  nodesDS.get().forEach(n => {
    const k = String(n.label || '').replace(/\(\)$/, '').replace(/^\./, '').toLowerCase();
    if (k) (byName[k] = byName[k] || []).push(n.id);
  });
  const orig = {};                          // node id -> {color,size,borderWidth}
  let lit = [], frozen = false, lastSeen = 0, lastData = null;
  const $ = id => document.getElementById(id);
  $('lv-freeze').onclick = () => { frozen = !frozen; $('lv-freeze').textContent = frozen ? 'Resume' : 'Freeze'; };
  function restore() {
    if (!lit.length) return;
    nodesDS.update(lit.map(id => Object.assign({ id }, orig[id])));
    lit = [];
  }
  function heat(f) {                        // 0..1 -> amber..red
    const r = 255, g = Math.round(200 - 170 * f), b = 40;
    return `rgb(${r},${g},${b})`;
  }
  function esc(s) { return String(s).replace(/[&<>]/g, c => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;' }[c])); }
  window.gc2pcLive = function (d) {
    lastSeen = Date.now();
    if (frozen) return;
    lastData = d;
    restore();
    const max = d.hits.length ? d.hits[0][1] : 1;
    const upd = [];
    d.hits.forEach(([name, n]) => {
      (byName[name.toLowerCase()] || []).forEach(id => {
        const cur = nodesDS.get(id); if (!cur) return;
        if (!orig[id]) orig[id] = { color: cur.color, size: cur.size, borderWidth: cur.borderWidth || 1, font: cur.font };
        const f = Math.log(1 + n) / Math.log(1 + max);
        const c = heat(f);
        upd.push({ id, color: { background: c, border: name === d.last ? '#ffffff' : c }, size: 30 + 40 * f,
                   font: { size: 22, color: '#ffffff', strokeWidth: 4, strokeColor: '#000000' },
                   borderWidth: name === d.last ? 5 : 1 });
        lit.push(id);
      });
    });
    nodesDS.update(upd);
    if ($('lv-follow').checked && d.hits.length) {
      const ids = byName[d.hits[0][0].toLowerCase()];
      if (ids) network.focus(ids[0], { scale: 1.1, animation: { duration: 300 } });
    }
    const stalled = d.stalled > 2;
    $('lv-status').innerHTML = `<b>${esc(d.game)}</b> &middot; frame ${d.frame} &middot; ${d.fps.toFixed(1)} fps` +
      (stalled ? ` &middot; <span style="color:#ff6b6b"><b>no new frame for ${d.stalled.toFixed(1)} s</b></span>` : '');
    let h = `<div>Last host call: <b>${esc(d.last)}</b><br>Last GX call: ${esc(d.gx)}</div>`;
    h += '<div style="margin-top:8px;color:#aaa">Host functions called in the last moment (click to find):</div><table style="width:100%">';
    d.hits.slice(0, 25).forEach(([name, n]) => {
      const on = !!byName[name.toLowerCase()];
      h += `<tr><td style="cursor:${on ? 'pointer' : 'default'};color:${on ? '#ffd27a' : '#888'}" data-n="${esc(name)}">${esc(name)}</td><td style="text-align:right">${n}</td></tr>`;
    });
    h += '</table><div style="margin-top:8px;color:#aaa">Guest threads (game code, address + nearest known function):</div>';
    d.threads.forEach(t => {
      h += `<div>${t.running ? '&#9654;' : '&nbsp;&nbsp;'} t${t.i} <i>${esc(t.state)}</i> &middot; ${esc(t.at)}</div>`;
    });
    $('lv-body').innerHTML = h;
    $('lv-body').querySelectorAll('td[data-n]').forEach(td => td.onclick = () => {
      const ids = byName[td.dataset.n.toLowerCase()];
      if (ids) { network.focus(ids[0], { scale: 1.4, animation: { duration: 400 } }); network.selectNodes([ids[0]]); }
    });
  };
  function poll() {
    if (!frozen) {
      const s = document.createElement('script');
      s.src = 'live_state.js?t=' + Date.now();
      s.onload = s.onerror = () => s.remove();
      document.body.appendChild(s);
    }
    if (lastSeen && Date.now() - lastSeen > 3000 && !frozen)
      $('lv-status').innerHTML = '<span style="color:#ff6b6b">The game stopped writing (closed, crashed, or not responding). Last state shown.</span>';
    setTimeout(poll, POLL_MS);
  }
  poll();
})();
</script>
'''


ORG = r"""
<style>
  #gc2pc-sub { padding: 12px; border-bottom: 1px solid var(--border); }
  #gc2pc-sub h3 { font-size: 13px; color: var(--text-2); margin: 0 0 8px; text-transform: uppercase; letter-spacing: 0.05em; }
  #gc2pc-sub .sub-item { display: flex; align-items: center; gap: 8px; padding: 3px 4px; cursor: pointer; border-radius: 4px; font-size: 12px; }
  #gc2pc-sub .sub-item:hover { background: var(--border); }
  #gc2pc-sub .sub-item.off { opacity: 0.35; }
  #gc2pc-sub .sub-dot { width: 13px; height: 13px; border-radius: 50%; flex-shrink: 0; }
  #gc2pc-sub .sub-name { flex: 1; }
  #gc2pc-sub .sub-n { color: var(--count); font-size: 11px; }
  #gc2pc-sub .sub-btns { display: flex; gap: 6px; margin-top: 8px; flex-wrap: wrap; }
  #gc2pc-sub button { font-size: 11px; padding: 3px 7px; cursor: pointer; }
  #gc2pc-sub .sub-hint { color: var(--count); font-size: 11px; margin-top: 6px; }
</style>
<script>
/* gc2pc: colour the graph by subsystem (which part of the project a node belongs to), with a key.  The 100+ automatic
 * communities each got a colour of their own, which could not be told apart; here every node gets one of a dozen
 * subsystem colours, decided by the file it comes from (and, for SDK functions without a file, by its name), and the
 * graph is laid out with each subsystem in its own area.  Click a key entry to show only that subsystem. */
(function () {
  const SUBS = [
    ['gfx',   'Graphics (GX, renderer, textures)', '#F28E2B'],
    ['core',  'Boot, OS, threads, runtime core',  '#4E79A7'],
    ['audio', 'Audio (AX, DSP, streaming)',        '#59A14F'],
    ['io',    'Disc, video timing, controllers',   '#B07AA1'],
    ['card',  'Memory card / saves',               '#17BECF'],
    ['sdk',   'Other SDK host functions',          '#9D7660'],
    ['plat',  'Window, menu, platform',            '#EDC948'],
    ['conv',  'Converter (DOL -> C)',              '#E15759'],
    ['name',  'SDK naming / signatures',           '#FF7FD0'],
    ['app',   'Launcher and installer',            '#A0CBE8'],
    ['test',  'Tests and helper tools',            '#B5BD68'],
    ['docs',  'Findings, handoffs, notes',         '#BAB0AC'],
    ['other', 'Types and outside names (u32, SDL, Win32)', '#5F5F5F'],
  ];
  const COLOR = Object.fromEntries(SUBS.map(s => [s[0], s[2]]));
  const RULES = [   // first match wins: [regex on the source file, subsystem]
    [/^findings\/|AGENTS\.md$|CLAUDE\.md$|README/i, 'docs'],
    [/(^|\/)(Launcher|Installer)\.ps1$|\.bat$/i, 'app'],
    [/^source\/tests\//, 'test'],
    [/runtime\/gx\/|runtime\/patches\/|hle\/gx_null\.c$|tools\/gen_gx\.py$|CMakeLists\.txt$/, 'gfx'],
    [/hle\/(audio\.c|dsp_)/, 'audio'],
    [/hle\/vi_dvd_pad\.c$|tools\/gcm_extract\.py$/, 'io'],
    [/hle\/card\.c$/, 'card'],
    [/runtime\/platform_|runtime\/main_aurora|win_restart|hle\/platform_headless/, 'plat'],
    [/runtime\/(rt\.c|hw\.c|main_headless\.c)$|hle\/(os|thread|lowmem)\.c$|hle\/hle\.h$|recomp\/rt\.h$|ipl_font/, 'core'],
    [/tools\/(funcdb|sdkalign|sigdb|sdkverify|build_db|symbols|splits|units)\.py$|sdk_sigs/, 'name'],
    [/^source\/recomp\/|tools\/(translate|link|cfg|ppc|dol|rel|align|analyze)\.py$|^source\/games\//, 'conv'],
    [/^source\/tools\//, 'test'],
  ];
  const NAME_RULES = [   // SDK function names (host code in extra.c, nodes with no file)
    [/^_*GX|^gx_|texture|tex_/i, 'gfx'], [/^_*(AX|AI|AR|ARQ|DSP|DTK|MIX|SYN|SND)/, 'audio'],
    [/^_*CARD/, 'card'], [/^_*(DVD|VI|PAD|SI|EXI)/, 'io'], [/^_*(OS|PPC|__start|rt_)/, 'core'],
  ];
  function sub(n) {
    const f = n.source_file || '', lbl = String(n.label || '').replace(/^\./, '');
    for (const [re, k] of RULES) if (re.test(f)) {
      return k;
    }
    if (!f || /hle\/extra\.c$/.test(f)) {
      for (const [re, k] of NAME_RULES) if (re.test(lbl)) return k;
      return f ? 'sdk' : 'other';
    }
    return 'other';
  }
  const all = nodesDS.get();
  const catOf = {}, count = {}, communityColor = {};
  all.forEach(n => { const k = sub(n); catOf[n.id] = k; count[k] = (count[k] || 0) + 1; communityColor[n.id] = n.color; });
  function colorFor(k) { const c = COLOR[k]; return { background: c, border: c, highlight: { background: '#ffffff', border: c }, hover: { background: c, border: '#ffffff' } }; }
  const DIM = { background: 'rgba(128,128,128,0.12)', border: 'rgba(128,128,128,0.2)' };
  let mode = 'sub', only = null;
  function paint() {
    nodesDS.update(all.map(n => ({ id: n.id, color: mode === 'sub' ? (only && catOf[n.id] !== only ? DIM : colorFor(catOf[n.id])) : communityColor[n.id] })));
    document.querySelectorAll('#gc2pc-sub .sub-item').forEach(el => el.classList.toggle('off', !!only && el.dataset.k !== only));
  }
  // layout: each subsystem gets its own area (a ring of areas, bigger subsystems further apart), nodes spiral inside it
  function arrange() {
    const keys = SUBS.map(s => s[0]).filter(k => count[k]);
    const R = 2600, upd = [], idx = {};
    keys.forEach((k, i) => { idx[k] = { cx: R * Math.cos(2 * Math.PI * i / keys.length), cy: R * Math.sin(2 * Math.PI * i / keys.length), j: 0 }; });
    all.forEach(n => { const a = idx[catOf[n.id]]; const j = a.j++; upd.push({ id: n.id, x: a.cx + 22 * Math.sqrt(j) * Math.cos(j * 2.4), y: a.cy + 22 * Math.sqrt(j) * Math.sin(j * 2.4) }); });
    nodesDS.update(upd);
  }
  const box = document.createElement('div'); box.id = 'gc2pc-sub';
  let h = '<h3>Subsystems (key)</h3>';
  SUBS.forEach(([k, name, c]) => { if (count[k]) h += `<div class="sub-item" data-k="${k}"><span class="sub-dot" style="background:${c}"></span><span class="sub-name">${name}</span><span class="sub-n">${count[k]}</span></div>`; });
  h += '<div class="sub-btns"><button id="sub-all">Show all</button><button id="sub-mode">Colour by community</button><button id="sub-arrange">Re-arrange by subsystem</button></div>';
  h += '<div class="sub-hint">Click a subsystem to show only it; click it again for all.</div>';
  box.innerHTML = h;
  const sb = document.getElementById('sidebar'), tw = document.getElementById('theme-wrap');
  if (sb) sb.insertBefore(box, tw ? tw.nextSibling : sb.firstChild);
  box.querySelectorAll('.sub-item').forEach(el => el.onclick = () => { only = only === el.dataset.k ? null : el.dataset.k; mode = 'sub'; document.getElementById('sub-mode').textContent = 'Colour by community'; paint(); });
  document.getElementById('sub-all').onclick = () => { only = null; paint(); };
  document.getElementById('sub-mode').onclick = e => { mode = mode === 'sub' ? 'com' : 'sub'; only = null; e.target.textContent = mode === 'sub' ? 'Colour by community' : 'Colour by subsystem'; paint(); };
  document.getElementById('sub-arrange').onclick = () => { arrange(); network.setOptions({ physics: { enabled: true } }); network.stabilize(200); };
  arrange();   // before the first stabilisation, so the physics starts from grouped positions
  paint();
})();
</script>
"""


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else 'graphify-out'
    src = os.path.join(out, 'graph.html')
    html = open(src, encoding='utf-8').read()
    i = html.rfind('</body>')
    if i < 0: i = len(html)
    html = html[:i] + ORG + LIVE + html[i:]   # ORG first: the live view keeps the subsystem colours to restore
    html = html.replace('<title>', '<title>LIVE - ', 1)
    dst = os.path.join(out, 'live_graph.html')
    open(dst, 'w', encoding='utf-8').write(html)
    print('wrote', dst)


if __name__ == '__main__':
    main()
