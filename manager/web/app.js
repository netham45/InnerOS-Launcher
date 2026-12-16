/* SPDX-License-Identifier: GPL-3.0-or-later */
'use strict';
const $ = id => document.getElementById(id);
let next = 0, socket, polling, deepLinkHandled = false;
let panel = $('installations-panel'), panelOpener, editing, snapshot;
let noticeTimer;
const createSubmit = $('create').querySelector('[type="submit"]');
let managerBusy = true;
let stripeOK = false, converting = false, preallocOK = false, preallocating = false;
const swapForm = $('settings-swap');
const swapInput = swapForm.elements.swap_gib;
const swapSubmit = swapForm.querySelector('[type="submit"]');
const swapProgress = $('settings-swap-status');
let savedSwap, savingSwap = false;
const artworkProfiles = new Map([['bazzite','Bazzite'], ['debian','Debian'], ['fedora','Fedora'], ['kubuntu','Kubuntu'], ['ubuntu','Ubuntu']]);
const profileNames = new Map([['arch','Arch Linux'], ['kodi','Kubuntu + Kodi (HTPC)'],
    ['retroarch','Kubuntu + RetroArch'], ...artworkProfiles]);
async function api(path, body) {
    const opts = body === undefined ? {} : {method: 'POST', headers: {'X-InnerOS':'1','Content-Type':'application/json'}, body: JSON.stringify(body)};
    const r = await fetch('/api/' + path, opts);
    if (r.status === 204) return null;
    const reply = await r.json();
    if (!r.ok) throw Object.assign(new Error(reply.error), {status:r.status});
    return reply;
}
function notice(error, message = '') {
    clearTimeout(noticeTimer);
    $('error').textContent = error ? error.message : '';
    $('feedback').textContent = message;
    if (message) noticeTimer = setTimeout(notice, 3500);
}
function showPanel(id, opener) {
    if (panel.id === 'edit-panel' && panel.id !== id) closeGrow();
    if (panel.id === 'create-panel' && panel.id !== id) $('create').elements.password.value = '';
    if (panel.id === id) return;
    panel.hidden = true;
    panel = $(id);
    panel.hidden = false;
    $('toolbar').hidden = id === 'run-panel';
    notice();
    if (id === 'installations-panel') {
        const target = panelOpener;
        panelOpener = null;
        if (target?.isConnected && !target.closest('[hidden]') && !target.disabled) target.focus();
    } else {
        panelOpener = opener;
        if (id === 'logs-panel') $('logs').scrollTop = $('logs').scrollHeight;
    }
}
for (const trigger of document.querySelectorAll('[data-panel]'))
    trigger.onclick = () => showPanel(trigger.dataset.panel, trigger);
for (const back of document.querySelectorAll('[data-back]'))
    back.onclick = () => showPanel('installations-panel');
function logs() {
    if (!polling || socket) return;
    socket = new WebSocket('ws://' + location.host + '/ws/logs?from=' + next);
    socket.onmessage = ev => {
        const l = JSON.parse(ev.data), view = $('logs');
        const follow = !view.clientHeight || view.scrollHeight - view.scrollTop - view.clientHeight < 10;
        if (l.gap) { view.append(document.createTextNode('… earlier log lines were dropped …\n')); next = l.from; }
        else { view.append(document.createTextNode(`${l.source} ${l.level}: ${l.text}\n`)); next = l.seq + 1; }
        while (view.childNodes.length > 1000) view.firstChild.remove();
        if (follow) view.scrollTop = view.scrollHeight;
    };
    socket.onclose = () => { socket = null; if (polling) setTimeout(logs, 1200); };
}
async function action(path, message) {
    try { await api(path, {}); await refresh(); notice(null, message); }
    catch (e) { requestError(e); }
}
function launchPhase(phase) {
    const steps = Array.from($('run-steps').children);
    const active = steps.findIndex(el => el.dataset.phase === phase);
    for (const [i, step] of steps.entries()) {
        step.classList.toggle('done', i < active);
        if (i === active) step.setAttribute('aria-current', 'step');
        else step.removeAttribute('aria-current');
    }
    if (active >= 0) $('run-status').textContent = steps[active].textContent;
    else if (phase === 'collector') $('run-status').textContent = 'Waiting for the PC log collector on port 9634…';
}
async function launch(id, name, opener, dashboard = false) {
    $('run-name').textContent = name;
    $('run-actions').hidden = true;
    launchPhase();
    $('run-status').textContent = 'Requesting launch…';
    showPanel('run-panel', opener);
    try {
        await api('run/' + id, {dashboard});
        let phase;
        while (panel.id === 'run-panel') {
            const status = await api('status');
            if (!status.busy || status.active !== id || status.phase === 'idle')
                throw new Error(status.message || 'Linux stopped before the frontend was ready.');
            if (phase !== status.phase) {
                phase = status.phase;
                launchPhase(phase);
            }
            if (phase === 'ready') {
                $('run-status').textContent = 'Frontend ready. You can close this page.';
                $('run-actions').hidden = false;
                return;
            }
            await new Promise(resolve => setTimeout(resolve, 350));
        }
    } catch(e) {
        if (e.status === 401) requestError(e);
        else {
            $('run-status').textContent = e.message;
            $('run-actions').hidden = false;
        }
    }
}
function button(label, fn, disabled = false) {
    const b = document.createElement('button');
    b.type = 'button'; b.textContent = label; b.onclick = fn; b.disabled = disabled;
    b.dataset.action = label;
    return b;
}
const archivePath = (item, op) => `installs/${item.id}/${op}`;
const fields = (f, names) => Object.fromEntries(names.map(name => {
    const e = f.elements[name];
    return [name, e.type === 'checkbox' ? e.checked : ['number','range'].includes(e.type) ? e.valueAsNumber : e.value];
}));
const editNames = ['name','extra_cmdline','venus_profile'];
const memoryBudgetMiB = 10752;
function memoryValues(form) {
    const split = form.elements.memory_split;
    return {system_ram_gib:split.valueAsNumber, vram_mib:Number(split.dataset.vram)};
}
function displayMemory(form, vram) {
    const split = form.elements.memory_split, ram = split.valueAsNumber;
    const spare = memoryBudgetMiB - ram * 1024 - vram;
    split.dataset.vram = vram;
    const values = `${ram} GiB system RAM · ${vram} MiB video RAM`;
    split.setAttribute('aria-valuetext', values);
    split.nextElementSibling.value = spare ? `${values} · ${spare} MiB unassigned` : values;
}
for (const id of ['edit','create']) {
    const form = $(id), split = form.elements.memory_split;
    split.oninput = () => displayMemory(form, Math.min(8192, memoryBudgetMiB - split.valueAsNumber * 1024));
}
displayMemory($('create'), 4096);
function editValues(item) {
    return {
        name:item.name,
        system_ram_gib:item.memory.system_ram_gib, vram_mib:item.memory.vram_mib,
        extra_cmdline:item.boot.extra_cmdline, venus_profile:item.venus_profile ?? ''
    };
}
function edit(item, opener) {
    editing = item;
    const form = $('edit'), e = form.elements, values = editValues(item);
    for (const k of editNames) e[k].value = values[k];
    e.memory_split.value = values.system_ram_gib;
    displayMemory(form, values.vram_mib);
    $('disk-size').value = `${item.storage.disk_gib} GiB`;
    updateConvert();
    $('edit-name').textContent = item.name;
    closeGrow();
    $('edit-save-status').hidden = true;
    showPanel('edit-panel', opener);
}
$('edit').onsubmit = async ev => {
    ev.preventDefault();
    const item = editing, form = ev.target, submit = form.querySelector('[type="submit"]');
    if (submit.disabled) return;
    const label = submit.textContent;
    submit.disabled = true; submit.textContent = 'Saving…';
    try {
        await api(archivePath(item,'edit'),{...fields(form,editNames), ...memoryValues(form)});
        await refresh();
        if (editing === item && panel.id === 'edit-panel') showPanel('installations-panel');
        notice(null, 'Installation saved.');
    } catch(e) { requestError(e); }
    finally { submit.textContent = label; submit.disabled = false; }
};
function updateConvert() {
    const convert = $('convert-disk');
    convert.hidden = !stripeOK || !editing || !!editing.storage.root_sets;
    convert.disabled = managerBusy || converting;
    const prealloc = $('prealloc-disk');
    prealloc.hidden = !preallocOK || !editing;
    prealloc.disabled = managerBusy || preallocating;
}
$('prealloc-disk').onclick = async () => {
    const item = editing;
    preallocating = true;
    updateConvert();
    try {
        await api(archivePath(item,'prealloc'), {});
        notice(null, 'Holes allocated: new writes into this disk no longer allocate on the SSD.');
    } catch (e) { requestError(e); }
    finally { preallocating = false; updateConvert(); }
};
$('convert-disk').onclick = async () => {
    const item = editing;
    converting = true;
    updateConvert();
    try {
        await api(archivePath(item,'convert'), {});
        const saved = (await refresh()).find(i => i.id === item.id);
        if (editing === item && panel.id === 'edit-panel' && saved) {
            editing = saved;
            $('grow-open').focus();
        }
        notice(null, 'Disk converted to stripes.');
    } catch (e) { requestError(e); }
    finally { converting = false; updateConvert(); }
};
function closeGrow() {
    $('grow-form').hidden = true;
    $('grow-open').setAttribute('aria-expanded','false');
}
$('grow-cancel').onclick = () => { closeGrow(); $('grow-open').focus(); };
$('grow-open').onclick = async () => {
    if (!$('grow-form').hidden) { closeGrow(); return; }
    const item = editing, form = $('grow-form'), input = form.elements.add_gib;
    try {
        const disk = await api(archivePath(item,'grow'));
        if (editing !== item || panel.id !== 'edit-panel') return;
        $('disk-size').value = `${disk.disk_gib} GiB`;
        $('grow-space').textContent = disk.max_add_gib ? `You can add up to ${disk.max_add_gib} GiB.` : 'There is no free space to grow this disk.';
        input.max = disk.max_add_gib;
        form.reset();
        input.disabled = form.querySelector('[type="submit"]').disabled = !disk.max_add_gib;
        form.hidden = false;
        $('grow-open').setAttribute('aria-expanded','true');
        (input.disabled ? $('grow-cancel') : input).focus();
    } catch(e) { requestError(e); }
};
$('grow-form').onsubmit = async ev => {
    ev.preventDefault();
    const item = editing, form = ev.target, input = form.elements.add_gib;
    const submit = form.querySelector('[type="submit"]');
    const add_gib = input.valueAsNumber;
    submit.disabled = true;
    try {
        await api(archivePath(item,'grow'), {add_gib});
        const saved = (await refresh()).find(i => i.id === item.id);
        if (editing === item && panel.id === 'edit-panel') {
            if (saved) $('disk-size').value = `${saved.storage.disk_gib} GiB`;
            closeGrow(); $('grow-open').focus();
        }
        notice(null, `Disk grew by ${add_gib} GiB.`);
    } catch(e) { requestError(e); }
    finally { submit.disabled = false; }
};
let profiles;
function profileChoice() {
    const f = $('create').elements, bazzite = f.profile.value === 'bazzite';
    const minimum = profiles[f.profile.value].minimum_disk_gib;
    f.disk_gib.min = minimum;
    if (f.disk_gib.valueAsNumber < minimum) f.disk_gib.value = minimum;
    f.packages.disabled = bazzite;
}
async function loadProfiles() {
    try {
        profiles = await api('profiles');
        $('create').elements.profile.replaceChildren(...Object.keys(profiles).map(name => new Option(profileName(name),name)));
        profileChoice(); $('new-panel').hidden = $('empty-create').hidden = false;
    } catch(e) { requestError(e); }
}
$('create').elements.profile.onchange = profileChoice;
$('create').onsubmit = async ev => {
    ev.preventDefault();
    if (createSubmit.disabled) return;
    const f = ev.target, data = {...fields(f,['id','name','hostname','username','password','profile','location','disk_gib']), ...memoryValues(f)};
    data.packages = f.elements.packages.disabled ? [] : [...new Set(f.elements.packages.value.trim().split(/\s+/).filter(Boolean))];
    try {
        await api('installs',data);
        f.reset(); profileChoice(); displayMemory(f,4096);
        await refresh();
        if (panel.id === 'create-panel') showPanel('installations-panel');
        notice(null, 'Installer started.');
    } catch(e) { requestError(e); }
};
$('import').onsubmit = async ev => {
    ev.preventDefault();
    const form = ev.target, submit = form.querySelector('[type="submit"]');
    submit.disabled = true;
    try {
        const r = await fetch('/api/import',{method:'POST',headers:{'X-InnerOS':'1','Content-Type':'application/gzip'},body:form.elements.archive.files[0]});
        const o = await r.json();
        if (!r.ok) throw Object.assign(new Error(o.error), {status:r.status});
        form.reset();
        const item = (await refresh()).find(i => i.id === o.id);
        if (panel.id === 'import-panel' && item && !item.error) edit(item, panelOpener);
        notice(null, 'Installation imported.');
    } catch(e) { requestError(e); }
    finally {
        submit.disabled = false;
        if (panel.id === 'import-panel' && document.activeElement === document.body) submit.focus();
    }
};
function profileName(profile) {
    return profileNames.get(profile) || profile;
}
function card(item, status, openDetails) {
    const row = $('install-card').content.firstElementChild.cloneNode(true);
    row.dataset.install = item.id;
    const title = row.querySelector('h2'), state = row.querySelector('.state');
    const active = status.active === item.id && status.pid > 0;
    const complete = item.status?.state === 'complete';
    const phase = item.error ? 'failed' : active ? 'running' : item.status?.state || 'pending';
    title.textContent = item.name || item.id;
    title.id = `install-title-${item.id}`;
    row.setAttribute('aria-labelledby', title.id);
    row.querySelector('.card-title p').textContent = item.error ? 'Invalid configuration' : profileName(item.distro.profile);
    const profile = item.distro?.profile;
    if (artworkProfiles.has(profile)) row.dataset.distro = profile;
    state.dataset.state = phase;
    state.textContent = {complete:'Ready', running:'Running', pending:'Not installed', failed:'Failed'}[phase] || phase;
    const warnings = [item.error || item.status?.error];
    const last = item.status?.last_session;
    if (last?.swap_step) {
        const hint = status.swap_gib ? ' To boot without swap, set Swap size to 0 in Settings.' : '';
        warnings.push(`Swap setup failed at ${last.swap_step} (errno ${last.swap_errno}).${hint}`);
    }
    const warning = row.querySelector('.card-warning');
    warning.textContent = warnings.filter(Boolean).join(' ');
    warning.hidden = !warning.textContent;
    if (item.error) return row;

    const info = row.querySelector('.card-info'), actions = row.querySelector('.actions');
    info.textContent = `${item.storage.disk_gib} GiB disk · ${item.memory.system_ram_gib} GiB system RAM`;
    info.hidden = actions.hidden = false;
    if (active) {
        const shutdown = button('Shut down', () => action('shutdown', 'Shutdown requested.'));
        shutdown.className = 'primary';
        actions.append(shutdown);
    } else {
        const run = button('Run', ev => launch(item.id, item.name, ev.currentTarget), !complete || status.busy);
        run.className = 'primary';
        actions.append(run);
    }
    if (complete) {
        const registered = Boolean(item.dashboard?.title_id);
        const dashboard = button(registered ? 'Update dashboard tile' : 'Add to dashboard', () =>
            action(archivePath(item,'dashboard'), registered ? 'Dashboard tile updated.' : 'Added to the PS5 dashboard.'), status.busy);
        dashboard.dataset.action = 'dashboard';
        actions.append(dashboard);
        if (!status.busy) {
            const a = document.createElement('a');
            a.className = 'action'; a.dataset.action = a.textContent = 'Export';
            a.href = '/api/' + archivePath(item,'export'); a.download = `inneros-${item.id}.tar.gz`;
            actions.append(a);
        }
    }
    actions.append(button('Edit', ev => edit(item, ev.currentTarget), status.busy));
    const more = document.createElement('details'), summary = document.createElement('summary');
    more.className = 'more';
    more.open = openDetails;
    summary.className = 'control';
    summary.dataset.action = summary.textContent = 'More';
    more.append(summary);
    if (active) {
        more.append(button('Force shutdown', () => {
            if (confirm('Immediately halt the guest without waiting for it to shut down?')) action('force');
        }), button('Kill helper', () => {
            if (confirm('Kill the foreground helper? A PS5 restart may be required and data may be lost.')) action('kill');
        }));
    } else {
        const remove = button('Delete installation', () => {
            if (confirm(`Permanently delete ${item.name} and its disks?`)) action(archivePath(item,'delete'), 'Installation deleted.');
        }, status.busy);
        remove.className = 'danger';
        more.append(remove);
    }
    actions.append(more);
    return row;
}

function statusText(status) {
    if (!status.busy) return status.message || 'Ready';
    if (status.phase === 'collector') return 'Waiting for the PC log collector on port 9634…';
    const op = status.operation;
    if (!op) return status.active ? `Running ${status.active}` : 'Busy';
    const name = status.active ? ` ${status.active}` : '';
    const stage = op.step ? ` — ${op.step}` : '';
    const gib = 1024 ** 3;
    const progress = op.total_bytes ? ` (${(op.done_bytes / gib).toFixed(1)}/${op.total_bytes / gib} GiB)` : '…';
    return `${op.label}${name}${stage}${progress}`;
}
function updateSwapControls() {
    swapInput.disabled = swapSubmit.disabled = savingSwap || managerBusy;
    swapProgress.hidden = !savingSwap && !managerBusy;
}
async function refresh() {
    const [ls, status] = await Promise.all([api('installs'), api('status')]);
    const text = statusText(status), banner = $('status'), progress = $('edit-save-status');
    if (banner.textContent !== text) banner.textContent = text;
    progress.hidden = !status.operation || editing?.id !== status.active || panel.id !== 'edit-panel';
    if (!progress.hidden && progress.textContent !== text) progress.textContent = text;
    managerBusy = status.busy;
    stripeOK = status.stripe_ok;
    preallocOK = status.prealloc_ok;
    updateConvert();
    $('new-panel').disabled = $('empty-create').disabled = createSubmit.disabled = managerBusy;
    if (status.swap_gib !== savedSwap) swapInput.value = savedSwap = status.swap_gib;
    if (managerBusy && swapProgress.textContent !== text) swapProgress.textContent = text;
    updateSwapControls();
    // Allocation progress doesn't change any card controls.
    const {operation, ...cardStatus} = status;
    const rendered = JSON.stringify([ls,cardStatus]);
    if (rendered === snapshot) return ls;
    snapshot = rendered;
    $('status').parentElement.dataset.state = status.busy ? 'active' : 'ready';
    const view = $('installs'), focused = document.activeElement;
    const current = focused.closest('[data-install]');
    const expanded = new Set(Array.from(view.querySelectorAll('details[open]'), d => d.closest('[data-install]').dataset.install));
    view.replaceChildren(...ls.map(item => card(item,status,expanded.has(item.id))));
    $('empty-installs').hidden = ls.length > 0;
    // An edit view may be open while the corresponding card is replaced.
    const replacement = old => {
        const id = old.closest('[data-install]').dataset.install;
        const row = Array.from(view.children).find(el => el.dataset.install === id);
        if (!row) return;
        return Array.from(row.querySelectorAll('[data-action]')).find(el => el.dataset.action === old.dataset.action && !el.disabled)
            || row.querySelector('.primary:not([disabled])');
    };
    if (panelOpener?.closest('[data-install]') && !panelOpener.isConnected) panelOpener = replacement(panelOpener);
    if (current) replacement(focused)?.focus();
    return ls;
}
function signIn() {
    if (panel.id !== 'installations-panel') showPanel('installations-panel');
    clearInterval(polling);
    polling = null;
    if (socket) socket.close();
    $('manager').hidden = $('toolbar').hidden = true;
    $('loading').hidden = true;
    $('login-panel').hidden = false;
    $('token').textContent = '';
    $('login').elements.token.focus();
}
// The synthetic-dump and controlled-panic rows exist only behind the explicit test toggle, which the manager clears after one session.
function panicTestRows() {
    const f = $('settings').elements;
    $('panic-test-rows').hidden = !f.panic_test.checked;
    if (!f.panic_test.checked) f.panic_synth.checked = f.panic_panic.checked = false;
}
function requestError(error) {
    if (error.status === 401) {
        if ($('login-panel').hidden) signIn();
        notice(new Error('Your session ended. Enter the current code to connect again.'));
    } else notice(error);
}
const profilingNames = ['core_rec', 'core_prof', 'core_coord', 'comp', 'gpud', 'radv', 'venus', 'hcpu', 'core_hostwait', 'gasp'];
async function open() {
    try {
        const cfg = await api('settings');
        const f = $('settings').elements;
        f.bind.checked = cfg.http.bind === '0.0.0.0';
        f.wait_for_pc_collector.checked = cfg.streamer.wait_for_pc_collector;
        f.cpus.checked = cfg.cpus === 'all';
        f.mesa_cache.value = cfg.mesa_cache;
        f.failed_unit_diag.checked = cfg.failed_unit_diag;
        f.bfs_batch.checked = cfg.disk.bfs_batch;
        f.prealloc.checked = cfg.disk.prealloc;
        f.prealloc.disabled = !cfg.disk.prealloc_supported && !cfg.disk.prealloc;   // gated on the startup probe and the declared feature; an already-on switch can still be turned off
        const preNote = $('prealloc-note');
        if (!preNote.dataset.base) preNote.dataset.base = preNote.textContent;
        preNote.textContent = preNote.dataset.base + (cfg.disk.prealloc_supported ? '' : ' Not available now: the console did not grant the allocation privilege, or the installed core and frontend do not support it, so it has no effect.');
        f.panic_mode.value = cfg.panic.mode;
        f.panic_test.checked = cfg.panic.test;
        f.panic_synth.checked = cfg.panic.synth;
        f.panic_panic.checked = cfg.panic.panic;
        panicTestRows();
        const batchNote = $('bfs-batch-note');
        if (!batchNote.dataset.base) batchNote.dataset.base = batchNote.textContent;
        batchNote.textContent = batchNote.dataset.base + (cfg.disk.bfs_batch_supported ? '' : ' The installed core or frontend does not support it yet, so it has no effect until they are updated.');
        for (const name of profilingNames) f[name].checked = cfg.profiling[name];
        f.pf_targets.value = cfg.profiling.targets;
        $('autoload-setting').hidden = !cfg.autoload_available;
        $('autoload').checked = cfg.autoload;
        $('token').textContent = cfg.token;
        $('rotate').hidden = !cfg.can_rotate_token;
        $('login-panel').hidden = $('loading').hidden = true;
        $('manager').hidden = $('toolbar').hidden = false;
        if (!profiles) await loadProfiles();
        const installs = await refresh();
        const deep = location.pathname.match(/^\/run\/([a-z0-9-]+)$/);
        if (!polling) {
            polling = setInterval(() => refresh().catch(requestError), 3000);
            logs();
        }
        if (deep && !deepLinkHandled) {
            deepLinkHandled = true;
            const id = deep[1];
            launch(id, installs.find(item => item.id === id)?.name || id, null, true);
        }
    } catch(e) {
        $('loading').hidden = true;
        if (e.status === 401) signIn();
        else notice(e);
    }
}
$('login').onsubmit = async ev => {
    ev.preventDefault();
    const f = ev.target;
    try {
        await api('login', {token:f.elements.token.value.toUpperCase()});
        f.reset(); notice(); await open();
    } catch(e) { notice(e); f.elements.token.select(); }
};
/* Settings changes are saved immediately. The PS5
 * browser has no form.requestSubmit(), so the save is called directly. */
async function saveSettings() {
    const f = $('settings').elements;
    const profiling = {};
    for (const name of profilingNames) profiling[name] = f[name].checked;
    profiling.targets = f.pf_targets.value.trim();
    try {
        const settings = {bind:f.bind.checked ? '0.0.0.0' : '127.0.0.1',
            wait_for_pc_collector:f.wait_for_pc_collector.checked,
            cpus:f.cpus.checked ? 'all' : 'game', mesa_cache:f.mesa_cache.value,
            failed_unit_diag:f.failed_unit_diag.checked, disk:{bfs_batch:f.bfs_batch.checked, prealloc:f.prealloc.checked},
            panic:{mode:f.panic_mode.value, test:f.panic_test.checked,
                synth:f.panic_test.checked && f.panic_synth.checked, panic:f.panic_test.checked && f.panic_panic.checked},
            profiling};
        await api('settings', settings);
        notice(null, 'Settings saved.');
    } catch(e) { requestError(e); }
}
// Save in order so a second checkbox change compares against the completed save.
let settingsSave = Promise.resolve();
function queueSettingsSave() {
    settingsSave = settingsSave.then(saveSettings);
}
$('settings').onchange = () => { panicTestRows(); queueSettingsSave(); };
$('settings').onsubmit = ev => { ev.preventDefault(); queueSettingsSave(); };
swapForm.onsubmit = async ev => {
    ev.preventDefault();
    if (swapSubmit.disabled) return;
    const swap_gib = swapInput.valueAsNumber;
    savingSwap = true;
    swapProgress.textContent = 'Updating shared swap…';
    updateSwapControls();
    try {
        await api('settings/swap', {swap_gib});
        await refresh();
        notice(null, swap_gib ? 'Shared swap size saved.' : 'Swap disabled.');
    } catch(e) { requestError(e); }
    finally { savingSwap = false; updateSwapControls(); }
};
async function autoload(enable, previous) {
    try {
        await api('settings/autoload',{enable});
        $('autoload').checked = enable;
        notice(null, enable ? 'Payload Manager autoload enabled.' : 'Payload Manager autoload disabled.');
    } catch(e) { $('autoload').checked = previous; requestError(e); }
}
$('autoload').onchange = ev => {
    const checked = ev.target.checked;
    if (checked && !confirm('Enable the Payload Manager autoload list, including InnerOS?')) ev.target.checked = false;
    else autoload(checked, !checked);
};
let diagnosticsUrl;
$('diagnostics-download').onclick = async ev => {
    const warning = $('diagnostics-warning').textContent;
    if (!confirm(warning + '\n\nDownload developer diagnostics?')) return;
    const button = ev.currentTarget;
    button.disabled = true;
    notice(null, 'Preparing developer diagnostics…');
    if (diagnosticsUrl) URL.revokeObjectURL(diagnosticsUrl);
    diagnosticsUrl = null;
    try {
        const r = await fetch('/api/settings/diagnostics', {method:'POST', headers:{'X-InnerOS':'1'}});
        if (!r.ok) {
            const reply = await r.json();
            throw Object.assign(new Error(reply.error), {status:r.status});
        }
        // The manager caps the archive. Wait for the complete response so a
        // failed stream shows an error rather than saving a partial download.
        const url = URL.createObjectURL(await r.blob());
        diagnosticsUrl = url;
        const a = document.createElement('a');
        a.href = url; a.download = 'inneros-diagnostics.tar.gz';
        document.body.append(a);
        a.click();
        a.remove();
        setTimeout(() => {
            if (diagnosticsUrl === url) {
                URL.revokeObjectURL(url);
                diagnosticsUrl = null;
            }
        }, 60000);
        notice(null, 'Developer diagnostics download requested.');
    } catch(e) {
        requestError(e.status ? e : new Error('Could not download developer diagnostics.'));
    } finally {
        button.disabled = false;
    }
};
$('rotate').onclick = async () => {
    if (!confirm('Generate a new access code? Other devices will have to connect again.')) return;
    try { $('token').textContent = (await api('settings/token', {})).token; notice(null, 'New access code generated.'); }
    catch(e) { requestError(e); }
};
open();
