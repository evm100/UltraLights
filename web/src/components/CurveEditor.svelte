<script>
  // A daylight curve over 24 hours: the light level drawn in the colour it will have, with
  // the four times (rise, full, fade, off) as handles to drag, a marker for now, and the
  // colour points of the sunrise and sunset ramps. Reusable for any light, not just a tank.
  // Evaluated by lib/program.js, which matches what the node runs.
  import { ANCHORS, daylight, fmt, hhmm, spans, stopsOk, PHASE_NAMES } from "../lib/program.js";
  import { kelvinToRgb } from "../lib/color.js";

  let { value, onchange = () => {}, readonly = false, nowSec = null, showStops = true } = $props();

  const W = 720, H = 200, PAD = 22, STEP = 5; // minutes per snap
  const X = (min) => PAD + (min / 1440) * (W - 2 * PAD);
  const Y = (lvl) => H - PAD - lvl * (H - 2 * PAD);
  const hex = (c) => `rgb(${c[0]},${c[1]},${c[2]})`;

  let svg;
  let drag = $state(null); // anchor being dragged
  let draft = $state(null); // times while dragging

  let d = $derived(draft ? { ...value, times: draft } : value);
  let valid = $derived(!!spans(d.times) && stopsOk(d.rise) && stopsOk(d.set));
  let samples = $derived.by(() => {
    if (!valid) return [];
    const out = [];
    for (let m = 0; m <= 1440; m += 5) {
      const l = daylight(d, (m % 1440) * 60);
      out.push({ m, level: l.level, rgb: l.rgb, raw: l.level / (d.scale || 1) || 0 });
    }
    return out;
  });
  let area = $derived(samples.length ? `M${X(0)},${Y(0)} ` + samples.map((s) => `L${X(s.m)},${Y(s.level)}`).join(" ") + ` L${X(1440)},${Y(0)} Z` : "");
  let shape = $derived((d.scale ?? 1) < 1 && samples.length ? samples.map((s, i) => `${i ? "L" : "M"}${X(s.m)},${Y(s.raw)}`).join(" ") : "");
  let now = $derived(valid && nowSec != null ? daylight(d, nowSec) : null);
  let sp = $derived(spans(d.times));

  function minutesAt(e) {
    const r = svg.getBoundingClientRect();
    const f = ((e.clientX - r.left) / r.width) * W;
    const m = ((f - PAD) / (W - 2 * PAD)) * 1440;
    return ((Math.round(m / STEP) * STEP) % 1440 + 1440) % 1440;
  }
  function down(e, a) {
    if (readonly) return;
    e.preventDefault();
    drag = a;
    draft = { ...value.times };
    svg.setPointerCapture(e.pointerId);
  }
  function move(e) {
    if (!drag) return;
    const t = { ...draft, [drag]: fmt(minutesAt(e)) };
    if (spans(t)) draft = t; // only valid days: the order round the clock never flips
  }
  function up() {
    if (!drag) return;
    const t = draft;
    drag = null; draft = null;
    if (ANCHORS.some((a) => t[a] !== value.times[a])) onchange({ ...value, times: t });
  }
  function setTime(a, v) {
    const t = { ...value.times, [a]: v };
    if (spans(t)) onchange({ ...value, times: t });
  }

  // Stops: colour points along a ramp. at is 0..1 of the ramp's length.
  function setStop(which, i, patch) {
    const list = (value[which] ?? []).map((s, j) => (j === i ? { ...s, ...patch } : s));
    if (patch.color === null) delete list[i].color;
    onchange({ ...value, [which]: list });
  }
  function addStop(which) {
    const list = [...(value[which] ?? [])];
    if (list.length >= 6) return;
    const gaps = [0, ...list.map((s) => s.at), 1];
    let best = 0;
    for (let i = 1; i < gaps.length; i++) if (gaps[i] - gaps[i - 1] > gaps[best + 1] - gaps[best]) best = i - 1;
    const at = Math.round(((gaps[best] + gaps[best + 1]) / 2) * 100) / 100;
    const l = daylight(value, ((hhmm(value.times[which === "rise" ? "rise" : "fade"]) + at * spans(value.times)[which === "rise" ? 0 : 2]) % 1440) * 60);
    list.splice(best, 0, { at, level: Math.round((l.level / (value.scale || 1)) * 100) / 100, k: l.k });
    onchange({ ...value, [which]: list });
  }
  function removeStop(which, i) {
    onchange({ ...value, [which]: (value[which] ?? []).filter((_, j) => j !== i) });
  }
  const toHex = (c) => "#" + c.map((v) => v.toString(16).padStart(2, "0")).join("");
  const fromHex = (h) => [1, 3, 5].map((i) => parseInt(h.slice(i, i + 2), 16));
  const stopMinute = (which, s) => hhmm(value.times[which === "rise" ? "rise" : "fade"]) + s.at * (sp ? sp[which === "rise" ? 0 : 2] : 0);
  const NAMES = { rise: "Sunrise starts", full: "Full day", fade: "Sunset starts", off: "Dark" };
</script>

<div class="curve stack" style="gap:12px">
  <svg bind:this={svg} viewBox={`0 0 ${W} ${H}`} class:dragging={!!drag} role="img"
       aria-label={`Daylight curve: sunrise ${d.times.rise} to ${d.times.full}, sunset ${d.times.fade} to ${d.times.off}`}
       onpointermove={move} onpointerup={up} onpointercancel={up}>
    <defs>
      <linearGradient id="sky" x1="0" x2="1" y1="0" y2="0">
        {#each samples as s}<stop offset={s.m / 1440} stop-color={hex(s.rgb)} />{/each}
      </linearGradient>
    </defs>
    {#each [0, 6, 12, 18, 24] as h}
      <line x1={X(h * 60)} x2={X(h * 60)} y1={PAD - 6} y2={H - PAD} class="grid" />
      <text x={X(h * 60)} y={H - 4} class="tick">{String(h % 24).padStart(2, "0")}:00</text>
    {/each}
    <line x1={PAD} x2={W - PAD} y1={Y(0)} y2={Y(0)} class="grid" />
    <line x1={PAD} x2={W - PAD} y1={Y(1)} y2={Y(1)} class="grid faintline" />
    {#if valid}
      <path d={area} fill="url(#sky)" fill-opacity="0.85" />
      {#if shape}<path d={shape} class="shape" />{/if}
      {#each ["rise", "set"] as which}
        {#each value[which] ?? [] as s}
          {@const m = stopMinute(which, s)}
          <circle cx={X(((m % 1440) + 1440) % 1440)} cy={Y(s.level * (d.scale ?? 1))} r="4" class="stopdot"
                  fill={hex(s.color ?? kelvinToRgb(s.k))} />
        {/each}
      {/each}
      {#if now}
        <line x1={X(nowSec / 60)} x2={X(nowSec / 60)} y1={PAD - 8} y2={H - PAD} class="now" />
        <circle cx={X(nowSec / 60)} cy={Y(now.level)} r="5" fill={hex(now.rgb)} class="nowdot" />
      {/if}
    {:else}
      <text x={W / 2} y={H / 2} class="tick">These times don't make a day</text>
    {/if}
    {#each ANCHORS as a}
      {@const m = hhmm(d.times[a])}
      <g class="handle" class:ro={readonly} onpointerdown={(e) => down(e, a)} role="button" tabindex="-1" aria-label={`${NAMES[a]} ${d.times[a]}`}>
        <line x1={X(m)} x2={X(m)} y1={PAD - 6} y2={H - PAD} />
        <rect x={X(m) - 9} y={H - PAD - 9} width="18" height="18" rx="9" />
        <text x={X(m)} y={PAD - 10}>{d.times[a]}</text>
      </g>
    {/each}
  </svg>

  {#if now}
    <div class="row small muted" style="gap:10px">
      <span class="swatch" style={`background:${hex(now.rgb)}`}></span>
      Now: {PHASE_NAMES[now.phase]} · {Math.round(now.level * 100)}% · {now.k} K
    </div>
  {/if}

  {#if !readonly}
    <div class="times">
      {#each ANCHORS as a}
        <label class="stack" style="gap:4px">
          <span class="label">{NAMES[a]}</span>
          <input class="input" type="time" step="300" value={value.times[a]} onchange={(e) => setTime(a, e.currentTarget.value)} />
        </label>
      {/each}
    </div>
    {#if sp}<div class="small faint">Sunrise {sp[0]} min · full day {Math.floor(sp[1] / 60)} h {sp[1] % 60} min · sunset {sp[2]} min</div>{/if}

    <div class="day row">
      <span class="label" style="min-width:90px">Midday</span>
      <label class="row small">Level <input class="input num" type="number" min="0" max="1" step="0.05" value={value.day.level}
        onchange={(e) => onchange({ ...value, day: { ...value.day, level: Math.min(1, Math.max(0, +e.currentTarget.value)) } })} /></label>
      <label class="row small">Kelvin <input class="input num" type="number" min="1000" max="20000" step="100" value={value.day.k}
        onchange={(e) => onchange({ ...value, day: { ...value.day, k: Math.min(20000, Math.max(1000, +e.currentTarget.value)) } })} /></label>
      <span class="swatch" style={`background:${hex(value.day.color ?? kelvinToRgb(value.day.k))}`}></span>
    </div>

    {#if showStops}
      {#each ["rise", "set"] as which}
        <div class="stack" style="gap:6px">
          <div class="row" style="justify-content:space-between">
            <span class="label">{which === "rise" ? "Sunrise colours" : "Sunset colours"}</span>
            <button class="btn ghost sm" disabled={(value[which] ?? []).length >= 6} onclick={() => addStop(which)}>Add point</button>
          </div>
          {#each value[which] ?? [] as s, i}
            <div class="stop row">
              <span class="swatch" style={`background:${hex(s.color ?? kelvinToRgb(s.k))}`}></span>
              <label class="row small">At <input class="input num" type="number" min="0.01" max="0.99" step="0.05" value={s.at}
                onchange={(e) => setStop(which, i, { at: +e.currentTarget.value })} /></label>
              <span class="small faint">{fmt(stopMinute(which, s))}</span>
              <label class="row small">Level <input class="input num" type="number" min="0" max="1" step="0.05" value={s.level}
                onchange={(e) => setStop(which, i, { level: Math.min(1, Math.max(0, +e.currentTarget.value)) })} /></label>
              <label class="row small">K <input class="input num" type="number" min="1000" max="20000" step="100" value={s.k}
                onchange={(e) => setStop(which, i, { k: Math.min(20000, Math.max(1000, +e.currentTarget.value)) })} /></label>
              <label class="row small" title="An exact colour for RGB lights; white channels still follow the Kelvin">
                <input type="checkbox" checked={!!s.color} onchange={(e) => setStop(which, i, { color: e.currentTarget.checked ? kelvinToRgb(s.k) : null })} /> Colour
              </label>
              {#if s.color}<input type="color" value={toHex(s.color)} onchange={(e) => setStop(which, i, { color: fromHex(e.currentTarget.value) })} />{/if}
              <button class="btn ghost sm" aria-label="Remove point" onclick={() => removeStop(which, i)}>✕</button>
            </div>
          {/each}
          {#if !stopsOk(value[which])}<div class="msg err small">Points must be in order, between 0 and 1 of the ramp.</div>{/if}
        </div>
      {/each}
    {/if}
  {/if}
</div>

<style>
  svg { width: 100%; height: auto; touch-action: none; user-select: none; }
  .grid { stroke: var(--line); stroke-width: 1; }
  .faintline { stroke-dasharray: 3 5; }
  .tick { fill: var(--faint, rgba(255,255,255,0.45)); font-size: 11px; text-anchor: middle; }
  .shape { fill: none; stroke: rgba(255, 255, 255, 0.35); stroke-dasharray: 4 4; }
  .now { stroke: rgba(255, 255, 255, 0.7); stroke-width: 1.5; stroke-dasharray: 2 3; }
  .nowdot { stroke: #fff; stroke-width: 2; }
  .stopdot { stroke: rgba(20, 17, 15, 0.9); stroke-width: 1.5; }
  .handle line { stroke: rgba(255, 255, 255, 0.35); stroke-width: 1; }
  .handle rect { fill: var(--accent); stroke: rgba(20, 17, 15, 0.9); stroke-width: 2; cursor: ew-resize; }
  .handle.ro rect { cursor: default; fill: rgba(255, 255, 255, 0.5); }
  .handle text { fill: var(--text); font-size: 11px; text-anchor: middle; font-weight: 600; }
  svg.dragging .handle rect { cursor: grabbing; }
  .times { display: grid; grid-template-columns: repeat(auto-fit, minmax(130px, 1fr)); gap: 10px; }
  .day, .stop { gap: 10px; flex-wrap: wrap; align-items: center; }
  .num { width: 80px; }
  .swatch { width: 18px; height: 18px; border-radius: 50%; border: 1px solid var(--line); flex: none; }
  input[type="color"] { width: 32px; height: 26px; border: none; background: none; padding: 0; }
</style>
