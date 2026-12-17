<script>
  // One home's programs: daylight curves for any lights (not just a tank) and timers. Curves
  // are edited here or on a panel; both use CurveEditor and run on the nodes.
  import { onMount, onDestroy } from "svelte";
  import { get, post, put, del, errText } from "../lib/api.js";
  import { live } from "../lib/live.svelte.js";
  import { defaultDaylight, secondsNow, PHASE_NAMES } from "../lib/program.js";
  import { LIGHT_PROGRAM_KINDS, windowText } from "../lib/systems.js";
  import CurveEditor from "./CurveEditor.svelte";

  let { home } = $props();
  let list = $state([]);
  let error = $state("");
  let note = $state("");
  let draft = $state(null); // { id | null, name, daylight, targets: Set-like object "dev/out" -> true }
  let nowSec = $state(0);
  let clock;
  let mine = $derived(home.can.includes("scenes"));

  let lights = $derived(Object.values(live.devices).filter((d) => d.home_id === home.id)
    .flatMap((d) => d.outputs.filter((o) => LIGHT_PROGRAM_KINDS.includes(o.kind)).map((o) => ({ dev: d.id, out: o.key, name: o.name || o.key, devName: d.name }))));
  let daylights = $derived(Object.fromEntries(list.filter((p) => p.doc.daylight).map((p) => [p.id, p.doc.daylight])));
  const names = (p) => p.doc.targets.map((t) => lights.find((l) => l.dev === t.dev && l.out === t.out)?.name ?? `${t.dev}/${t.out}`).join(", ");

  async function load() {
    try { list = await get(`/api/homes/${home.id}/programs`); } catch (e) { error = errText(e); }
  }
  onMount(() => { load(); nowSec = secondsNow(home.timezone); clock = setInterval(() => (nowSec = secondsNow(home.timezone)), 30000); });
  onDestroy(() => clearInterval(clock));

  async function act(fn, ok = "") {
    error = ""; note = "";
    try { const r = await fn(); note = ok; await load(); return r ?? true; } catch (e) { error = errText(e); }
  }
  function start(p = null) {
    const targets = {};
    for (const t of p?.doc.targets ?? []) targets[`${t.dev}/${t.out}`] = t.gain ?? 1;
    draft = { id: p?.id ?? null, name: p?.name ?? "Daylight", enabled: p?.enabled ?? true,
              daylight: structuredClone($state.snapshot(p?.doc.daylight ?? defaultDaylight())), targets };
  }
  async function save() {
    const targets = Object.entries(draft.targets).map(([k, g]) => {
      const [dev, out] = k.split("/");
      return g < 1 ? { dev, out, gain: g } : { dev, out };
    });
    const doc = { v: 1, name: draft.name.trim(), enabled: draft.enabled, daylight: draft.daylight, targets };
    const r = await act(() => (draft.id ? put(`/api/programs/${draft.id}`, doc) : post(`/api/homes/${home.id}/programs`, doc)), `${doc.name} saved.`);
    if (r) draft = null;
  }
  const toggle = (p) => act(() => put(`/api/programs/${p.id}`, { ...p.doc, enabled: !p.enabled }));
  const remove = (p) => confirm(`Delete "${p.name}"? Its lights stay as they are now.`) && act(() => del(`/api/programs/${p.id}`), "Deleted.");
</script>

<div class="stack" style="gap:10px">
  <span class="label">Daylight curves and timers</span>
  {#if error}<div class="msg err" role="alert">{error}</div>{/if}
  {#if note}<div class="msg ok" role="status">{note}</div>{/if}
  {#each list as p (p.id)}
    <div class="glass panel row item">
      <div class="stack grow" style="gap:2px;min-width:0">
        <strong>{p.name} <span class="tag">{p.doc.daylight ? "Curve" : "Timer"}</span>{#if !p.enabled} <span class="tag warn">Paused</span>{/if}</strong>
        <span class="small faint">
          {p.doc.daylight ? `${p.doc.daylight.times.rise}–${p.doc.daylight.times.off} · ${Math.round((p.doc.daylight.scale ?? 1) * 100)}%` : windowText(p.doc, daylights).join(", ")}
          {#if p.now?.phase} · now {PHASE_NAMES[p.now.phase] ?? p.now.phase}{/if} · {names(p) || "no outputs"}
        </span>
      </div>
      {#if mine}
        {#if p.doc.daylight}<button class="btn ghost sm" onclick={() => start(p)}>Edit</button>{/if}
        <button class="btn ghost sm" onclick={() => toggle(p)}>{p.enabled ? "Pause" : "Run"}</button>
        <button class="btn ghost sm" onclick={() => remove(p)}>Delete</button>
      {/if}
    </div>
  {/each}
  {#if !list.length}<span class="small faint">None yet. A curve brings lights up and down through the day in changing colour; timers live on panels (like an aquarium's CO2).</span>{/if}

  {#if draft}
    <div class="glass panel stack" style="gap:12px">
      <label class="row small">Name <input class="input" bind:value={draft.name} maxlength="64" /></label>
      <CurveEditor value={draft.daylight} {nowSec} onchange={(v) => (draft.daylight = v)} />
      <label class="stack" style="gap:4px"><span class="label">Brightness of the whole day: {Math.round((draft.daylight.scale ?? 1) * 100)}%</span>
        <input type="range" min="0" max="1" step="0.01" value={draft.daylight.scale ?? 1} oninput={(e) => (draft.daylight.scale = +e.currentTarget.value)} /></label>
      <span class="label">Lights that follow it</span>
      {#each lights as l (l.dev + l.out)}
        {@const k = `${l.dev}/${l.out}`}
        <div class="row" style="gap:10px">
          <label class="row grow" style="gap:8px"><input type="checkbox" checked={k in draft.targets}
            onchange={(e) => { if (e.currentTarget.checked) draft.targets[k] = 1; else delete draft.targets[k]; }} />
            {l.name} <span class="small faint">{l.devName}</span></label>
          {#if k in draft.targets}
            <label class="row small">Share <input class="input num" type="number" min="0" max="1" step="0.05" bind:value={draft.targets[k]} /></label>
          {/if}
        </div>
      {/each}
      <div class="row" style="gap:8px">
        <button class="btn ghost" onclick={() => (draft = null)}>Cancel</button>
        <button class="btn" disabled={!draft.name.trim() || !home.timezone} onclick={save}>Save</button>
      </div>
    </div>
  {:else if mine}
    <div><button class="btn ghost sm" disabled={!home.timezone} onclick={() => start()}>New daylight curve</button></div>
  {/if}
</div>

<style>
  .item { gap: 8px; align-items: center; flex-wrap: wrap; }
  .grow { flex: 1; }
  .num { width: 76px; }
</style>
