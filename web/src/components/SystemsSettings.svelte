<script>
  // Settings → Panels: group outputs into an aquarium panel with a role each (lights, CO2,
  // pump, air, heater, valve, feeder). Members leave their room's toggle and live on the panel.
  import { put, post, del, errText } from "../lib/api.js";
  import { live } from "../lib/live.svelte.js";
  import { loadHomes } from "../lib/homes.svelte.js";
  import { ROLES, SYSTEM_KINDS, rolesFor, guessRole } from "../lib/systems.js";

  let { home } = $props();
  let error = $state("");
  let note = $state("");
  let draft = $state(null); // { id | null, name, kind, room_id, members: {"dev/out": role | ""} }

  let outputs = $derived(Object.values(live.devices).filter((d) => d.home_id === home.id)
    .flatMap((d) => d.outputs.filter((o) => rolesFor(o.kind).length).map((o) => ({ dev: d.id, out: o.key, o, devName: d.name }))));
  const key = (m) => `${m.dev}/${m.out}`;
  let takenBy = $derived(Object.fromEntries((home.systems ?? []).flatMap((s) => s.members.map((m) => [key(m), s]))));

  function start(s = null) {
    const members = {};
    for (const m of s?.members ?? []) members[key(m)] = m.role;
    draft = { id: s?.id ?? null, name: s?.name ?? "Aquarium", kind: s?.kind ?? "aquarium", room_id: s?.room_id ?? "", members };
  }
  function toggle(x, on) { draft.members[key(x)] = on ? guessRole(x.o) : ""; }
  async function save() {
    error = ""; note = "";
    const members = outputs.filter((x) => draft.members[key(x)]).map((x) => ({ dev: x.dev, out: x.out, role: draft.members[key(x)] }));
    const doc = { v: 1, name: draft.name.trim(), kind: draft.kind, room_id: draft.room_id === "" ? null : Number(draft.room_id), members };
    try {
      const r = draft.id ? await put(`/api/systems/${draft.id}`, doc) : await post(`/api/homes/${home.id}/systems`, doc);
      note = `${doc.name} saved.`;
      draft = null;
      await loadHomes();
      return r;
    } catch (e) { error = errText(e); }
  }
  async function remove(s) {
    if (!confirm(`Remove the panel "${s.name}"? Its outputs go back to their rooms; curves and timers keep running.`)) return;
    try { await del(`/api/systems/${s.id}`); await loadHomes(); } catch (e) { error = errText(e); }
  }
</script>

<section class="glass panel stack">
  <span class="label">Panels</span>
  <p class="small muted">A panel gathers one setup's outputs, like an aquarium's lights, CO2, pump and feeder, on a page of its own.
    They leave their room's on/off, so switching off the living room never touches the tank.</p>
  {#if error}<div class="msg err" role="alert">{error}</div>{/if}
  {#if note}<div class="msg ok" role="status">{note}</div>{/if}

  {#each home.systems ?? [] as s (s.id)}
    <div class="row" style="justify-content:space-between;gap:8px">
      <a href={`#/systems/${s.id}`}><strong>{s.name}</strong></a>
      <span class="small faint grow">{s.members.length} output{s.members.length === 1 ? "" : "s"}</span>
      <button class="btn ghost sm" onclick={() => start(s)}>Edit</button>
      <button class="btn ghost sm" onclick={() => remove(s)}>Remove</button>
    </div>
  {/each}

  {#if draft}
    <div class="stack draft" style="gap:10px">
      <div class="row" style="gap:10px;flex-wrap:wrap">
        <label class="stack" style="gap:4px"><span class="label">Name</span><input class="input" bind:value={draft.name} maxlength="64" /></label>
        <label class="stack" style="gap:4px"><span class="label">Kind</span>
          <select class="input" bind:value={draft.kind}>{#each Object.entries(SYSTEM_KINDS) as [k, n]}<option value={k}>{n}</option>{/each}</select></label>
        <label class="stack" style="gap:4px"><span class="label">Room (optional)</span>
          <select class="input" bind:value={draft.room_id}><option value="">None</option>
            {#each home.rooms as r}<option value={r.id}>{r.name}</option>{/each}</select></label>
      </div>
      <span class="label">Outputs</span>
      {#each outputs as x (key(x))}
        {@const other = takenBy[key(x)]}
        {@const busy = other && other.id !== draft.id}
        <div class="row member" class:busy>
          <label class="row grow" style="gap:8px">
            <input type="checkbox" disabled={busy} checked={!!draft.members[key(x)]} onchange={(e) => toggle(x, e.currentTarget.checked)} />
            <span>{x.o.name || x.out}</span><span class="small faint">{x.devName} · {x.o.kind}{busy ? ` · in ${other.name}` : ""}</span>
          </label>
          {#if draft.members[key(x)]}
            <select class="input" value={draft.members[key(x)]} onchange={(e) => (draft.members[key(x)] = e.currentTarget.value)}>
              {#each rolesFor(x.o.kind) as r}<option value={r}>{ROLES[r]}</option>{/each}
            </select>
          {/if}
        </div>
      {:else}
        <span class="small faint">No outputs in this home yet.</span>
      {/each}
      <div class="row" style="gap:8px">
        <button class="btn ghost" onclick={() => (draft = null)}>Cancel</button>
        <button class="btn" disabled={!draft.name.trim()} onclick={save}>Save panel</button>
      </div>
    </div>
  {:else}
    <div><button class="btn ghost sm" onclick={() => start()}>New aquarium panel</button></div>
  {/if}
</section>

<style>
  .grow { flex: 1; }
  .draft { padding: 12px; border-radius: 12px; background: rgba(0, 0, 0, 0.2); }
  .member { gap: 10px; align-items: center; }
  .member.busy { opacity: 0.5; }
</style>
