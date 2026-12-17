<script>
  // A system's panel (an aquarium): the lights' daylight curve with its one scale slider, each
  // light following or held, the CO2 / pump / air timers, and the feeder. The curve and timers
  // run on the node itself, so the tank keeps its day if the server or Wi-Fi goes away.
  import { onMount, onDestroy } from "svelte";
  import { get, post, put, del, errText } from "../lib/api.js";
  import { live, sendSet, current } from "../lib/live.svelte.js";
  import { go } from "../lib/router.svelte.js";
  import { defaultDaylight, fmt, hhmm, secondsNow, daylight, windowOn, render } from "../lib/program.js";
  import { ROLES, LIGHT_PROGRAM_KINDS, membersOf, holdOf, holdText, windowText, whenText, onMinutes,
           FAULTS, SKIPS, nextFeed, logText } from "../lib/systems.js";
  import CurveEditor from "../components/CurveEditor.svelte";
  import HSlider from "../components/HSlider.svelte";

  let { id } = $props();
  let sys = $state(null);
  let error = $state("");
  let note = $state("");
  let nowSec = $state(0);
  let feeding = $state({}); // "dev/out" -> GET feeding
  let curveDraft = $state(null); // { pid, daylight } being edited
  let timerDraft = $state(null); // { pid | null, member, windows }
  let feedDraft = $state(null); // { key, times, max }
  let scale = $state(null); // live slider value while dragging
  let busy = $state(false);
  let clock;

  const can = (a) => sys?.can?.includes(a);
  let members = $derived(sys ? membersOf(sys, live.devices) : []);
  let lights = $derived(members.filter((m) => m.role === "light"));
  let timed = $derived(members.filter((m) => m.role !== "light" && m.role !== "feeder"));
  let feeders = $derived(members.filter((m) => m.role === "feeder"));
  let curves = $derived((sys?.programs ?? []).filter((p) => p.doc.daylight));
  let timers = $derived((sys?.programs ?? []).filter((p) => p.doc.window));
  let daylights = $derived(Object.fromEntries((sys?.programs ?? []).filter((p) => p.doc.daylight).map((p) => [p.id, p.doc.daylight])));
  let curve = $derived(curves[0] ?? null);
  const targets = (p) => new Set((p?.doc.targets ?? []).map((t) => `${t.dev}/${t.out}`));
  const timerFor = (m) => timers.find((p) => targets(p).has(`${m.dev}/${m.out}`));

  async function load() {
    try {
      sys = await get(`/api/systems/${id}`);
      for (const f of sys.doc.members.filter((m) => m.role === "feeder")) {
        feeding[`${f.dev}/${f.out}`] = await get(`/api/devices/${f.dev}/outputs/${f.out}/feeding`).catch(() => null);
      }
    } catch (e) { error = errText(e); }
  }
  const tick = () => (nowSec = secondsNow(sys?.timezone));
  onMount(() => { load().then(tick); clock = setInterval(tick, 20000); });
  onDestroy(() => clearInterval(clock));

  async function act(fn, ok = "") {
    error = ""; note = ""; busy = true;
    try { const r = await fn(); note = ok; await load(); return r ?? true; }
    catch (e) { error = errText(e); }
    finally { busy = false; }
  }
  const unpublished = (r) => (r?.sync?.unpublished?.length ? " Some nodes are offline: they'll get it when they reconnect." : "");

  // ---- lights
  async function createCurve() {
    const outs = lights.filter((m) => LIGHT_PROGRAM_KINDS.includes(m.o?.kind));
    if (!outs.length) { error = "None of this tank's lights can follow a curve (a cycle light can't)."; return; }
    const doc = { v: 1, name: `${sys.name} daylight`, enabled: true, daylight: defaultDaylight(),
                  targets: outs.map((m) => ({ dev: m.dev, out: m.out })) };
    const r = await act(() => post(`/api/homes/${sys.home_id}/programs`, doc));
    if (r) { note = `Daylight curve created.${unpublished(r)}`; }
  }
  function editCurve() { curveDraft = { pid: curve.id, daylight: structuredClone($state.snapshot(curve.doc.daylight)) }; }
  async function saveCurve() {
    const doc = { ...curve.doc, daylight: curveDraft.daylight };
    const r = await act(() => put(`/api/programs/${curve.id}`, doc));
    if (r) { curveDraft = null; note = `Curve saved and sent to the tank.${unpublished(r)}`; }
  }
  async function saveScale(v) {
    scale = v;
    const r = await act(() => put(`/api/programs/${curve.id}/scale`, { scale: v }));
    scale = null;
    if (r) note = `Brightness set to ${Math.round(v * 100)}% of the curve.${unpublished(r)}`;
  }
  async function setGain(m, gain) {
    const doc = structuredClone($state.snapshot(curve.doc));
    for (const t of doc.targets) if (t.dev === m.dev && t.out === m.out) { if (gain >= 1) delete t.gain; else t.gain = gain; }
    await act(() => put(`/api/programs/${curve.id}`, doc), "Saved.");
  }
  async function toggleEnabled(p) {
    await act(() => put(`/api/programs/${p.id}`, { ...p.doc, enabled: !p.enabled }), p.enabled ? `${p.name} paused: its outputs stay as they are.` : `${p.name} running.`);
  }
  const gainOf = (m) => curve?.doc.targets.find((t) => t.dev === m.dev && t.out === m.out)?.gain ?? 1;
  const resume = (m) => sendSet(m.dev, m.out, { auto: true });
  const release = (m) => sendSet(m.dev, m.out, { auto: false });
  const lookOf = (m) => current(m.o);
  const swatch = (m) => {
    const s = lookOf(m);
    if (!s.on) return "transparent";
    if (s.color) return `rgb(${s.color.join(",")})`;
    return "var(--accent)";
  };

  // ---- timers
  function editTimer(m) {
    const p = timerFor(m);
    timerDraft = { pid: p?.id ?? null, member: m, name: p?.name ?? `${sys.name} ${ROLES[m.role]}`,
                   windows: structuredClone($state.snapshot(p?.doc.window.windows ?? [{ on: "08:00", off: "18:00" }])) };
  }
  function setWhen(i, end, v) { timerDraft.windows[i][end] = v; }
  function relWhen(i, end, on) {
    const w = timerDraft.windows[i][end];
    if (on) timerDraft.windows[i][end] = { program: curve.id, at: end === "on" ? "rise" : "off", offset_min: 0 };
    else timerDraft.windows[i][end] = typeof w === "string" ? w : (resolveWhenDraft(w) ?? "08:00");
  }
  const resolveWhenDraft = (w) => (daylights[w.program] ? fmt(hhmm(daylights[w.program].times[w.at]) + (w.offset_min ?? 0)) : null);
  async function saveTimer() {
    const t = timerDraft;
    const old = t.pid ? timers.find((p) => p.id === t.pid) : null;
    const doc = { v: 1, name: t.name, enabled: old?.enabled ?? true, window: { windows: t.windows },
                  targets: old?.doc.targets ?? [{ dev: t.member.dev, out: t.member.out }] };
    const r = await act(() => (t.pid ? put(`/api/programs/${t.pid}`, doc) : post(`/api/homes/${sys.home_id}/programs`, doc)));
    if (r) { timerDraft = null; note = `${t.name} saved and sent to the tank.${unpublished(r)}`; }
  }
  async function removeTimer(p) {
    if (confirm(`Delete the timer "${p.name}"? The output stays as it is now.`)) await act(() => del(`/api/programs/${p.id}`), "Timer deleted.");
  }
  function onNowOf(p) { return p ? windowOn(p.compiled?.window ?? [], nowSec) : null; }

  // ---- feeder
  function editFeeding(m) {
    const f = feeding[`${m.dev}/${m.out}`];
    feedDraft = { key: `${m.dev}/${m.out}`, m, times: [...(f?.feed_times ?? [])], max: f?.max_per_day ?? 1 };
  }
  async function saveFeeding() {
    const { m, times, max } = feedDraft;
    if (new Set(times).size !== times.length) { error = "Each feed time once, please."; return; }
    const r = await act(() => put(`/api/devices/${m.dev}/outputs/${m.out}/feeding`, { feed_times: times, max_per_day: max }));
    if (r) { feedDraft = null; note = `Feeding schedule saved.${r.published ? "" : " The node is offline: it gets it when it reconnects."}`; }
  }
  const loaded = (m) => confirm("Every slot of the revolver is filled with food?") &&
    act(() => post(`/api/devices/${m.dev}/outputs/${m.out}/load`), "Marked as loaded.");
  const clearFault = (m) => confirm("Cleared the cause (jam, wiring)? The feeder will find its home position again.") &&
    act(() => post(`/api/devices/${m.dev}/outputs/${m.out}/clear_fault`), "Fault cleared.");
  const fs = (m) => current(m.o).feeder ?? null;
  const time = (unix) => new Date(unix * 1000).toLocaleString([], { weekday: "short", hour: "2-digit", minute: "2-digit", timeZone: sys?.timezone || undefined });

  async function removeSystem() {
    if (confirm(`Remove the panel "${sys.name}"? Its outputs go back to their rooms; curves and timers keep running.`) &&
        (await act(() => del(`/api/systems/${sys.id}`)))) go("/");
  }
</script>

<main class="page stack" style="gap:24px">
  {#if !sys}
    {#if error}<div class="msg err" role="alert">{error}</div>{:else}<div class="muted">Loading…</div>{/if}
  {:else}
    <section class="hero row" style="justify-content:space-between;align-items:flex-end">
      <div class="stack" style="gap:4px">
        <span class="label">Aquarium</span>
        <h1>{sys.name}</h1>
        {#if sys.timezone}<span class="small faint">Times are {sys.timezone} · now {fmt(nowSec / 60)}</span>{/if}
      </div>
      {#if can("manage")}
        <div class="row" style="gap:8px">
          <a class="btn ghost sm" href={`#/settings/${sys.home_id}`}>Edit members</a>
          <button class="btn ghost sm" onclick={removeSystem}>Remove panel</button>
        </div>
      {/if}
    </section>

    {#if error}<div class="msg err" role="alert">{error}</div>{/if}
    {#if note}<div class="msg ok" role="status">{note}</div>{/if}
    {#if !sys.timezone}
      <div class="glass panel small">The tank runs its day by the local clock: set the home's time zone in
        <a href={`#/settings/${sys.home_id}`}>settings</a> first.</div>
    {/if}

    <!-- ===================== lights ===================== -->
    {#if lights.length}
      <section class="glass panel stack" style="gap:16px">
        <div class="row" style="justify-content:space-between">
          <h2>Light</h2>
          {#if curve}
            <div class="row" style="gap:8px">
              <span class="tag" class:warn={!curve.enabled}>{curve.enabled ? "Running" : "Paused"}</span>
              {#if can("scenes")}<button class="btn ghost sm" disabled={busy} onclick={() => toggleEnabled(curve)}>{curve.enabled ? "Pause" : "Run"}</button>{/if}
            </div>
          {/if}
        </div>

        {#if !curve}
          <p class="muted small">No daylight curve yet. A curve brings the lights up from dark through a cool, blue sunrise to
            neutral daylight, then down through warm reds at sunset, on the node's own clock.</p>
          {#if can("scenes")}<div><button class="btn" disabled={busy || !sys.timezone} onclick={createCurve}>Create a daylight curve</button></div>{/if}
        {:else}
          {#if curveDraft}
            <CurveEditor value={curveDraft.daylight} {nowSec} onchange={(v) => (curveDraft.daylight = v)} />
            <div class="row" style="gap:8px">
              <button class="btn" disabled={busy} onclick={saveCurve}>Save curve</button>
              <button class="btn ghost" onclick={() => (curveDraft = null)}>Cancel</button>
              <button class="btn ghost sm" onclick={() => (curveDraft.daylight = { ...defaultDaylight(), scale: curveDraft.daylight.scale })}>Start from the default</button>
            </div>
          {:else}
            <CurveEditor value={{ ...curve.doc.daylight, scale: scale ?? curve.doc.daylight.scale ?? 1 }} {nowSec} readonly />
            {#if can("scenes")}<div><button class="btn ghost sm" onclick={editCurve}>Edit the curve</button></div>{/if}
          {/if}

          <div class="stack" style="gap:4px">
            <div class="row" style="justify-content:space-between">
              <span class="label">Brightness of the whole day</span>
              <strong>{Math.round((scale ?? curve.doc.daylight.scale ?? 1) * 100)}%</strong>
            </div>
            <HSlider label="Brightness of the whole day" value={scale ?? curve.doc.daylight.scale ?? 1} min={0} max={1} step={0.01}
              track="linear-gradient(90deg, rgba(255,255,255,0.08), var(--accent))" thumb="var(--accent)"
              disabled={!can("scenes") || busy} oninput={(v) => (scale = v)} onchange={saveScale} />
            <span class="small faint">Scales the curve's height without changing its times or colours: less light for the plants, less algae.</span>
          </div>
        {/if}

        <div class="stack" style="gap:8px">
          {#each lights as m (m.dev + m.out)}
            {@const h = holdOf(m.o)}
            {@const s = lookOf(m)}
            <div class="member row">
              <span class="dot" style={`background:${swatch(m)}`} class:off={!s.on}></span>
              <div class="stack grow" style="gap:2px;min-width:0">
                <a class="name" href={`#/light/${m.dev}/${m.out}`}>{m.o?.name ?? m.out}</a>
                <span class="small faint">
                  {#if !m.d?.online}Offline{:else}{s.on ? `${Math.round((s.level ?? 1) * 100)}%${s.cct ? ` · ${s.cct} K` : ""}` : "Off"}{/if}
                  {#if h} · {holdText(h, sys.timezone)}{:else if curve && LIGHT_PROGRAM_KINDS.includes(m.o?.kind)} · not on the curve{/if}
                </span>
              </div>
              {#if curve && targets(curve).has(`${m.dev}/${m.out}`) && can("scenes")}
                <label class="row small gain" title="This light's share of the curve">
                  Share <input class="input num" type="number" min="0" max="1" step="0.05" value={gainOf(m)}
                    onchange={(e) => setGain(m, Math.min(1, Math.max(0, +e.currentTarget.value)))} />
                </label>
              {/if}
              {#if h && h.mode !== "program" && m.o?.can?.includes?.("control") !== false}
                <button class="btn sm" disabled={!m.d?.online} onclick={() => resume(m)}>Resume curve</button>
              {:else if h?.mode === "program"}
                <button class="btn ghost sm" disabled={!m.d?.online} onclick={() => release(m)} title="Stop following until you resume">Take off curve</button>
              {/if}
            </div>
          {/each}
        </div>
      </section>
    {/if}

    <!-- ===================== timers ===================== -->
    {#if timed.length}
      <section class="glass panel stack" style="gap:14px">
        <h2>CO2, pumps and air</h2>
        {#each timed as m (m.dev + m.out)}
          {@const p = timerFor(m)}
          {@const s = lookOf(m)}
          {@const h = holdOf(m.o)}
          <div class="stack timer" style="gap:8px">
            <div class="member row">
              <span class="dot" class:off={!s.on} style={`background:${s.on ? "var(--info)" : "transparent"}`}></span>
              <div class="stack grow" style="gap:2px">
                <strong>{m.o?.name ?? m.out} <span class="tag">{ROLES[m.role]}</span></strong>
                <span class="small faint">
                  {#if !m.d?.online}Offline{:else}{s.on ? "On" : "Off"}{/if}
                  {#if p} · {windowText(p.doc, daylights).join(", ")} · {Math.round(onMinutes(p.doc, daylights) / 6) / 10} h a day{#if !p.enabled} · paused{/if}{:else} · no timer{/if}
                  {#if h && h.mode !== "program"} · {holdText(h, sys.timezone)}{/if}
                </span>
              </div>
              {#if h && h.mode !== "program"}<button class="btn sm" onclick={() => resume(m)}>Resume timer</button>{/if}
              {#if can("scenes")}
                <button class="btn ghost sm" onclick={() => editTimer(m)}>{p ? "Edit" : "Add timer"}</button>
                {#if p}<button class="btn ghost sm" onclick={() => toggleEnabled(p)}>{p.enabled ? "Pause" : "Run"}</button>{/if}
              {/if}
            </div>
            {#if p && curve && !timerDraft}
              <div class="bar" aria-hidden="true">
                {#each p.compiled?.window ?? [] as w}
                  {@const a = hhmm(w[0]) / 14.4}{@const b = hhmm(w[1]) / 14.4}
                  {#if b > a}<span style={`left:${a}%;width:${b - a}%`}></span>
                  {:else}<span style={`left:${a}%;width:${100 - a}%`}></span><span style={`left:0;width:${b}%`}></span>{/if}
                {/each}
                <i style={`left:${nowSec / 864}%`}></i>
              </div>
            {/if}
            {#if timerDraft?.member === m}
              <div class="stack draft" style="gap:10px">
                <label class="row small">Name <input class="input" bind:value={timerDraft.name} /></label>
                {#each timerDraft.windows as w, i}
                  <div class="row win">
                    {#each ["on", "off"] as end}
                      <div class="stack" style="gap:4px">
                        <span class="label">{end === "on" ? "On" : "Off"}</span>
                        {#if typeof w[end] === "string"}
                          <input class="input" type="time" value={w[end]} onchange={(e) => setWhen(i, end, e.currentTarget.value)} />
                        {:else}
                          <div class="row" style="gap:6px">
                            <input class="input num" type="number" min="-720" max="720" step="5" value={w[end].offset_min ?? 0}
                              onchange={(e) => (timerDraft.windows[i][end].offset_min = Math.round(+e.currentTarget.value))} />
                            <span class="small">min from</span>
                            <select class="input" value={w[end].at} onchange={(e) => (timerDraft.windows[i][end].at = e.currentTarget.value)}>
                              <option value="rise">sunrise</option><option value="full">full day</option>
                              <option value="fade">sunset start</option><option value="off">dark</option>
                            </select>
                          </div>
                          <span class="small faint">{whenText(w[end])} = {resolveWhenDraft(w[end])}</span>
                        {/if}
                        {#if curve}
                          <label class="row small"><input type="checkbox" checked={typeof w[end] !== "string"}
                            onchange={(e) => relWhen(i, end, e.currentTarget.checked)} /> Follow the light</label>
                        {/if}
                      </div>
                    {/each}
                    {#if timerDraft.windows.length > 1}
                      <button class="btn ghost sm" aria-label="Remove window" onclick={() => timerDraft.windows.splice(i, 1)}>✕</button>
                    {/if}
                  </div>
                {/each}
                <div class="row" style="gap:8px">
                  {#if timerDraft.windows.length < 4}
                    <button class="btn ghost sm" onclick={() => timerDraft.windows.push({ on: "12:00", off: "13:00" })}>Add a window</button>
                  {/if}
                  <span class="grow"></span>
                  {#if timerDraft.pid}<button class="btn ghost sm" onclick={() => removeTimer(timers.find((x) => x.id === timerDraft.pid))}>Delete timer</button>{/if}
                  <button class="btn ghost" onclick={() => (timerDraft = null)}>Cancel</button>
                  <button class="btn" disabled={busy || !sys.timezone} onclick={saveTimer}>Save</button>
                </div>
                {#if m.role === "co2" && curve}
                  <span class="small faint">Tip: CO2 usually starts an hour or two before the light and stops an hour before dark.</span>
                {/if}
              </div>
            {/if}
          </div>
        {/each}
      </section>
    {/if}

    <!-- ===================== feeder ===================== -->
    {#each feeders as m (m.dev + m.out)}
      {@const f = fs(m)}
      {@const info = feeding[`${m.dev}/${m.out}`]}
      {@const slots = info?.slots ?? 9}
      <section class="glass panel stack" style="gap:14px">
        <div class="row" style="justify-content:space-between">
          <h2>{m.o?.name ?? "Feeder"}</h2>
          {#if !m.d?.online}<span class="tag warn">offline</span>{:else if current(m.o).on}<span class="tag">turning</span>{/if}
        </div>
        <div class="feeder row">
          <svg viewBox="-50 -50 100 100" class="revolver" role="img" aria-label={`${f?.left ?? "?"} of ${slots} slots loaded`}>
            <circle r="46" class="rim" />
            {#each Array(slots) as _, i}
              {@const a = (i / slots) * Math.PI * 2 - Math.PI / 2}
              <circle cx={Math.cos(a) * 32} cy={Math.sin(a) * 32} r={Math.min(11, 90 / slots)} class:full={f && i < f.left} class="slot" />
            {/each}
            <text y="5" class="count">{f?.left ?? "–"}</text>
          </svg>
          <div class="stack grow" style="gap:6px">
            <div><strong>{f ? `${f.today} of ${f.max_today}` : "–"}</strong> <span class="muted small">feeds today</span></div>
            <div class="small muted">{f?.left ?? "?"} of {slots} portions left{f?.left === 0 ? " · refill it" : ""}</div>
            {#if f?.last}<div class="small muted">Last fed {time(f.last)}</div>{/if}
            {#if info}
              <div class="small muted">
                {#if info.feed_times.length}Feeds at {info.feed_times.join(", ")} · at most {info.max_per_day} a day · next {nextFeed(info.feed_times, nowSec / 60)}
                {:else}No feed times: the feeder never moves.{/if}
              </div>
            {/if}
          </div>
        </div>
        {#if f?.fault}<div class="msg err">{FAULTS[f.fault] ?? f.fault}</div>{/if}
        {#if f?.skip && !f.fault}<div class="msg warn small">{SKIPS[f.skip] ?? f.skip}</div>{/if}
        <div class="row" style="gap:8px;flex-wrap:wrap">
          <button class="btn ghost sm" disabled={busy || !m.d?.online} onclick={() => loaded(m)}>Loaded the revolver</button>
          {#if f?.fault}<button class="btn sm" disabled={busy || !m.d?.online} onclick={() => clearFault(m)}>Clear fault</button>{/if}
          {#if info?.can_edit}<button class="btn ghost sm" onclick={() => editFeeding(m)}>Feeding schedule</button>{/if}
        </div>
        <p class="small faint">There is no "feed now" button on purpose: the node feeds only at its feed times, keeps today's count in
          flash, and never goes over the day's cap, even if the schedule changes after a feed.</p>

        {#if feedDraft?.key === `${m.dev}/${m.out}`}
          <div class="stack draft" style="gap:10px">
            {#each feedDraft.times as t, i}
              <div class="row" style="gap:8px">
                <input class="input" type="time" value={t} onchange={(e) => (feedDraft.times[i] = e.currentTarget.value)} />
                <button class="btn ghost sm" aria-label="Remove time" onclick={() => feedDraft.times.splice(i, 1)}>✕</button>
              </div>
            {/each}
            {#if feedDraft.times.length < 4}<div><button class="btn ghost sm" onclick={() => feedDraft.times.push("08:30")}>Add a feed time</button></div>{/if}
            <label class="row small">At most
              <select class="input" bind:value={feedDraft.max}>{#each [1, 2, 3, 4] as n}<option value={n}>{n}</option>{/each}</select>
              feeds a day</label>
            {#if feedDraft.times.length > feedDraft.max}<div class="msg warn small">Only the first {feedDraft.max} feed time{feedDraft.max > 1 ? "s" : ""} each day will feed; the rest are skipped.</div>{/if}
            <span class="small faint">Feeds at least 4 hours apart. Lowering the cap takes effect today; raising it waits until tomorrow.</span>
            <div class="row" style="gap:8px">
              <button class="btn ghost" onclick={() => (feedDraft = null)}>Cancel</button>
              <button class="btn" disabled={busy} onclick={saveFeeding}>Save</button>
            </div>
          </div>
        {/if}

        {#if info?.log?.length}
          <details>
            <summary class="small muted">Feeding log (14 days)</summary>
            <ul class="log">
              {#each info.log as e}
                <li><span class="faint">{new Date(e.at).toLocaleString([], { weekday: "short", month: "short", day: "numeric", hour: "2-digit", minute: "2-digit", timeZone: sys.timezone || undefined })}</span> {logText(e)}</li>
              {/each}
            </ul>
          </details>
        {/if}
      </section>
    {/each}

    {#if !members.length}<div class="glass panel muted">This panel has no outputs yet{#if can("manage")}: add them in <a href={`#/settings/${sys.home_id}`}>settings</a>{/if}.</div>{/if}
  {/if}
</main>

<style>
  .hero { padding-top: 24px; gap: 14px; flex-wrap: wrap; }
  .hero h1 { font-size: clamp(1.8rem, 5vw, 2.6rem); }
  h2 { font-size: 1.15rem; margin: 0; }
  .grow { flex: 1; }
  .member { gap: 12px; align-items: center; flex-wrap: wrap; }
  .name { font-weight: 600; text-decoration: none; }
  .dot { width: 14px; height: 14px; border-radius: 50%; border: 1px solid var(--line); flex: none; }
  .dot.off { background: transparent !important; }
  .num { width: 76px; }
  .gain { gap: 6px; }
  .bar { position: relative; height: 8px; border-radius: 4px; background: rgba(255, 255, 255, 0.06); overflow: hidden; }
  .bar span { position: absolute; top: 0; bottom: 0; background: var(--info); opacity: 0.7; }
  .bar i { position: absolute; top: -2px; bottom: -2px; width: 2px; background: #fff; }
  .draft { padding: 12px; border-radius: 12px; background: rgba(0, 0, 0, 0.2); }
  .win { gap: 16px; align-items: flex-start; flex-wrap: wrap; }
  .feeder { gap: 18px; align-items: center; }
  .revolver { width: 110px; height: 110px; flex: none; }
  .rim { fill: rgba(255, 255, 255, 0.04); stroke: var(--line); }
  .slot { fill: transparent; stroke: var(--line); stroke-width: 1.5; }
  .slot.full { fill: var(--accent); stroke: transparent; }
  .count { fill: var(--text); font-size: 18px; font-weight: 700; text-anchor: middle; }
  .log { list-style: none; padding: 0; margin: 8px 0 0; display: grid; gap: 4px; font-size: 0.85rem; }
  .msg.warn { background: rgba(242, 196, 109, 0.12); }
</style>
