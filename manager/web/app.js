/* SPDX-License-Identifier: GPL-3.0-or-later */
'use strict';
const $ = id => document.getElementById(id);
let next = 0, socket, polling, deepLinkHandled = false;
let panel = $('installations-panel'), panelOpener, editing, snapshot;
let noticeTimer;
const createSubmit = $('create').querySelector('[type="submit"]');
let managerBusy = true;
let stripeOK = false, converting = false;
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
    const r = await fetch('/api/' + path, opts).catch(() => { throw new Error('InnerOS isn’t answering.'); });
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
    if (panel.id === 'usb-panel') closeUsb();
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
/* pin: the title of the pinned app to start in it. */
async function launch(id, name, opener, dashboard = false, pin = null) {
    $('run-name').textContent = name;
    $('run-actions').hidden = true;
    launchPhase();
    $('run-status').textContent = 'Requesting launch…';
    showPanel('run-panel', opener);
    try {
        await api(pin ? `pins/${pin}/start` : 'run/' + id, {dashboard});
        let phase, message = '';
        while (panel.id === 'run-panel') {
            const status = await api('status');
            if (!status.busy || status.active !== id || status.phase === 'idle')
                throw new Error(status.message || 'Linux stopped before the frontend was ready.');
            if (phase !== status.phase || message !== status.message) {
                phase = status.phase;
                message = status.message;
                launchPhase(phase);
                if (message) $('run-status').textContent = message;   /* e.g. waiting for the previous session to finish stopping */
            }
            if (phase === 'ready' && pin) {
                if (status.pin?.title_id !== pin) throw new Error('Another app was started instead.');
                $('run-status').textContent = status.pin.message;
                if (status.pin.state === 'failed') throw new Error(status.pin.message);
                if (status.pin.state !== 'waiting' && status.pin.state !== 'starting') {
                    $('run-actions').hidden = false;
                    return;
                }
            } else if (phase === 'ready') {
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
const editNames = ['name','extra_cmdline','venus_profile','autologin','share_localhost'];
function editValues(item) {
    return {
        name:item.name,
        extra_cmdline:item.boot.extra_cmdline, venus_profile:item.venus_profile ?? '',
        autologin:item.user.autologin === true,
        share_localhost:item.boot.share_localhost === true
    };
}
function edit(item, opener) {
    editing = item;
    const form = $('edit'), e = form.elements, values = editValues(item);
    for (const k of editNames) e[k][e[k].type === 'checkbox' ? 'checked' : 'value'] = values[k];
    // An installer without the option cannot say which file to change; switching it off stays possible.
    e.autologin.closest('label').hidden = !profiles?.[item.distro.profile]?.autologin_config && !values.autologin;
    $('disk-size').value = `${item.storage.disk_gib} GiB`;
    updateConvert();
    $('edit-name').textContent = item.name;
    closeGrow();
    $('edit-save-status').hidden = true;
    showPanel('edit-panel', opener);
}
$('edit').elements.share_localhost.onchange = ev => {
    if (ev.target.checked && !confirm('Share the PS5’s localhost with this installation?\n\nAny program in Linux will be able to run code as root on the PS5.'))
        ev.target.checked = false;
};
$('edit').onsubmit = async ev => {
    ev.preventDefault();
    const item = editing, form = ev.target, submit = form.querySelector('[type="submit"]');
    if (submit.disabled) return;
    const label = submit.textContent;
    submit.disabled = true; submit.textContent = 'Saving…';
    try {
        await api(archivePath(item,'edit'),fields(form,editNames));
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
}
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
    f.autologin.disabled = f.autologin.closest('label').hidden = !profiles[f.profile.value].autologin_config;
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
    const f = ev.target, data = fields(f,['id','name','hostname','username','password','profile','location','disk_gib']);
    data.autologin = f.elements.autologin.checked && !f.elements.autologin.disabled;
    data.packages = f.elements.packages.disabled ? [] : [...new Set(f.elements.packages.value.trim().split(/\s+/).filter(Boolean))];
    try {
        await api('installs',data);
        f.reset(); profileChoice();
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
        const r = await fetch('/api/import',{method:'POST',headers:{'X-InnerOS':'1','Content-Type':'application/gzip'},body:form.elements.archive.files[0]})
            .catch(() => { throw new Error('The upload was interrupted. Import the archive again.'); });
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
    info.textContent = `${item.storage.disk_gib} GiB disk`;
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
        actions.append(button('Export', () => exportInstall(item), status.busy));
    }
    actions.append(button('Edit', ev => edit(item, ev.currentTarget), status.busy));
    if (complete) actions.append(button('Pinned apps', ev => appsOpen(item, ev.currentTarget)));
    // USB rules change also while the installation runs.
    actions.append(button('USB devices', ev => usbOpen(item, ev.currentTarget)));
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
            if (confirm('Kill the foreground helper? Data may be lost.')) action('kill');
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

async function exportInstall(item) {
    try {
        await api(archivePath(item,'export'), {});
        const a = document.createElement('a');
        a.href = '/api/' + archivePath(item,'export'); a.download = `inneros-${item.id}.tar.gz`;
        document.body.append(a);
        a.click();
        a.remove();
        notice(null, 'Download started.');
    } catch(e) { requestError(e); }
}
function statusText(status) {
    if (!status.busy) return status.message || 'Ready';
    if (status.phase === 'collector') return 'Waiting for the PC log collector on port 9634…';
    const op = status.operation;
    if (!op && status.message) return status.message;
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
    updateConvert();
    if (panel.id === 'apps-panel') renderPins(ls);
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
        f.usb.checked = cfg.usb.enabled;
        f.zswap.checked = cfg.zswap === true;
        f.mesa_cache.value = cfg.mesa_cache;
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
        const deep = location.pathname.match(/^\/(run|app)\/([A-Za-z0-9-]+)$/);
        if (!polling) {
            polling = setInterval(() => refresh().catch(requestError), 3000);
            logs();
        }
        if (deep && !deepLinkHandled) {
            deepLinkHandled = true;
            const id = deep[2];
            if (deep[1] === 'app') {
                const item = installs.find(i => i.pins?.some(p => p.title_id === id));
                launch(item?.id, item?.pins.find(p => p.title_id === id).name || '', null, true, id);
            } else launch(id, installs.find(item => item.id === id)?.name || id, null, true);
        }
    } catch(e) {
        // The remembered code has to wait out the wrong-code limit like a typed one.
        if (e.status === 429) { notice(e); setTimeout(open, 5000); return; }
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
            cpus:f.cpus.checked ? 'all' : 'game', zswap:f.zswap.checked, mesa_cache:f.mesa_cache.value,
            usb:{enabled:f.usb.checked}, profiling};
        await api('settings', settings);
        notice(null, 'Settings saved.');
    } catch(e) { requestError(e); }
}
// Save in order so a second checkbox change compares against the completed save.
let settingsSave = Promise.resolve();
function queueSettingsSave() {
    settingsSave = settingsSave.then(saveSettings);
}
$('settings').onchange = queueSettingsSave;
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
const markNames = {suspended:'Stopped by a debugger or a crash', gpu:'Graphics error', coredump:'Crash dump requested'};
function markedApp(app) {
    const row = usbText('li', '', 'usb-item'), n = app.processes.length;
    const name = app.app_id === null ? 'App unknown' : app.title_id || (app.app_id ? `App ${app.app_id}` : 'Not part of an app');
    const chip = usbText('span', !app.marks ? 'Not read' : app.marks.length ? 'Marked' : 'No marks', 'state');
    if (app.marks?.length) chip.dataset.state = 'failed';
    row.append(usbText('h3', name), chip);
    if (app.marks?.length) row.append(usbText('p', app.marks.map(mark => markNames[mark]).join(' · ') +
        (n > 1 ? `. The PS5 says this of the app, so of at least one of its ${n} processes.` : ''), 'usb-reason'));
    if (app.error) row.append(usbText('p', `The PS5 didn’t answer (${app.error}).`, 'usb-reason'));
    row.append(usbText('small', app.processes.map(p => `${p.name} (${p.pid})` + (p.stopped ? ', stopped' : '') +
        (p.tracer ? `, debugged by ${p.tracer.name || 'process'} (${p.tracer.pid})` : '')).join(' · ')));
    return row;
}
$('marks-check').onclick = async ev => {
    const check = ev.currentTarget;
    check.disabled = true;
    notice();
    try {
        const {apps} = await api('debug-marks');
        const marked = apps.filter(a => a.marks?.length), unread = apps.filter(a => !a.marks);
        const found = apps.filter(a => !a.marks || a.marks.length || a.processes.some(p => p.tracer));
        const total = apps.reduce((sum, a) => sum + a.processes.length, 0);
        $('marks-summary').textContent = `${total} processes. ` + (marked.length ? `Marked: ${marked.length}.` : 'No marks found.') +
            (unread.length ? ` Not read: ${unread.reduce((sum, a) => sum + a.processes.length, 0)} processes.` : '');
        $('marks-found').replaceChildren(...found.map(markedApp));
        $('marks-rest').replaceChildren(...apps.filter(a => !found.includes(a)).map(markedApp));
        $('marks').hidden = false;
    } catch(e) { requestError(e); }
    finally { check.disabled = false; }
};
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
/* One installation's pinned apps: its tiles, and the apps that can have one. */
let appsItem, appsList, pinChoice, pinsRendered;
const appIcon = (item, app) => `/api/${archivePath(item,'icon')}/${app.kind}/${encodeURIComponent(app.app)}`;
const sameApp = (a, b) => a.kind === b.kind && a.app === b.app;
function picture(src, fallback) {
    const img = document.createElement('img');
    img.alt = '';
    img.loading = 'lazy';
    img.onerror = () => { img.onerror = null; img.src = fallback; };
    img.src = src;
    return img;
}
const distroIcon = item => `/assets/${artworkProfiles.has(item.distro.profile) ? item.distro.profile : 'inneros'}.png`;
async function appsOpen(item, opener) {
    appsItem = item;
    appsList = pinsRendered = undefined;
    $('apps-name').textContent = item.name;
    $('apps-search').value = '';
    $('apps').replaceChildren();
    $('apps-status').textContent = 'Reading the installation’s apps…';
    closePin();
    showPanel('apps-panel', opener);
    renderPins([item]);
    try {
        const list = await api(archivePath(item,'apps'));
        if (appsItem !== item) return;
        appsList = list;
        renderApps();
    } catch(e) {
        if (appsItem === item) $('apps-status').textContent = e.message;
        if (e.status === 401) requestError(e);
    }
}
function appRow(img, name, about, ...actions) {
    const row = usbText('li', '', 'usb-item'), head = usbText('div', '', 'app-head'), text = usbText('div', '', 'usb-about'), buttons = usbText('div', '', 'actions');
    text.append(usbText('h3', name), usbText('small', about));
    buttons.append(...actions);
    head.append(img, text, buttons);
    row.append(head);
    return row;
}
function renderPins(installs) {
    const item = installs.find(i => i.id === appsItem.id);
    if (!item || item.error) { showPanel('installations-panel'); return; }
    const pins = item.pins || [], view = JSON.stringify([pins, managerBusy]);
    $('pin-form').querySelector('[type="submit"]').disabled = managerBusy;
    if (view === pinsRendered) return;
    pinsRendered = view;
    appsItem = item;
    $('pins-busy').hidden = !managerBusy;
    $('no-pins').hidden = pins.length > 0;
    $('pins').replaceChildren(...pins.map(pin => {
        const start = button('Start', ev => launch(item.id, pin.name, ev.currentTarget, false, pin.title_id));
        start.className = 'primary';
        return appRow(picture(`/api/pins/${pin.title_id}/icon`, distroIcon(item)), pin.name,
            pin.on_quit === 'dashboard' ? 'Goes back to the PS5 dashboard when it quits' : 'Stays in Linux when it quits',
            start, button('Edit', () => choosePin(pin), managerBusy), button('Remove', async () => {
                if (!confirm(`Remove the tile of ${pin.name}? The app stays installed.`)) return;
                closePin();
                await action(`pins/${pin.title_id}/delete`, 'Tile removed.');
            }, managerBusy));
    }));
    renderApps();
}
function renderApps() {
    if (!appsList) return;
    const wanted = $('apps-search').value.trim().toLowerCase();
    const found = appsList.filter(app => app.name.toLowerCase().includes(wanted));
    $('apps-status').textContent = !appsList.length ? 'No apps found.' : !found.length ? 'No app has this name.' :
        `${found.length} app${found.length === 1 ? '' : 's'}. New ones appear here once Linux has saved them to its disk.`;
    $('apps').replaceChildren(...found.map(app => {
        const pinned = appsItem.pins?.some(pin => sameApp(pin, app));
        return appRow(picture(app.icon ? appIcon(appsItem, app) : distroIcon(appsItem), distroIcon(appsItem)), app.name, app.source,
            button(pinned ? 'Pinned' : 'Pin', () => choosePin(app), pinned || managerBusy));
    }));
}
$('apps-search').oninput = renderApps;
function loadPicture(src) {
    return new Promise((resolve, reject) => {
        const img = new Image();
        img.onload = () => resolve(img);
        img.onerror = reject;
        img.src = src;
    });
}
/* The app's own picture, or null if it has none. One that can't be read now is an error, after three tries: the tile must not get another picture unnoticed. */
async function ownPicture(app) {
    for (let left = 3; ; --left) {
        const r = await fetch(appIcon(appsItem, app)).catch(() => null);
        if (r?.status === 404) return null;
        const data = r?.ok ? await r.blob().catch(() => null) : null;
        if (data) {
            const url = URL.createObjectURL(data);
            try { return await loadPicture(url); } catch(e) { return null; } finally { URL.revokeObjectURL(url); }
        }
        if (left === 1) throw new Error(`The icon of ${app.name} can’t be read right now. Cancel and try again.`);
        await new Promise(done => setTimeout(done, 500));
    }
}
/* The tile's picture: cover art fills it, an icon stands on a plain ground. */
async function drawIcon(choice) {
    const canvas = $('pin-icon'), ctx = canvas.getContext('2d'), side = canvas.width;
    ctx.fillStyle = '#1b2438';
    ctx.fillRect(0, 0, side, side);
    $('pin-note').textContent = '';
    const own = await ownPicture(choice.app), img = own || await loadPicture(distroIcon(appsItem));
    if (pinChoice !== choice) return;
    if (!own) $('pin-note').textContent = `${choice.app.name} has no picture that can be used, so the tile shows the distribution’s.`;
    // An SVG without a size of its own has none here, either.
    const w = img.naturalWidth || side, h = img.naturalHeight || side, art = choice.app.kind !== 'desktop';
    const scale = art ? Math.max(side / w, side / h) : side * .72 / Math.max(w, h);
    ctx.imageSmoothingQuality = 'high';
    ctx.drawImage(img, (side - w * scale) / 2, art ? 0 : (side - h * scale) / 2, w * scale, h * scale);
}
function closePin() {
    pinChoice = undefined;
    $('pin-form').hidden = true;
}
// app: one from the list, or a pin.
function choosePin(app) {
    const form = $('pin-form'), e = form.elements, title = app.title_id;
    pinChoice = {app, title};
    $('pin-title').textContent = title ? `Edit ${app.name}` : `Pin ${app.name}`;
    form.querySelector('[type="submit"]').textContent = title ? 'Update tile' : 'Add to dashboard';
    e.name.value = app.name;
    e.on_quit.value = app.on_quit || 'stay';
    form.hidden = false;
    pinChoice.drawing = drawIcon(pinChoice);
    pinChoice.drawing.catch(e => { if (pinChoice?.title === title && pinChoice.app === app) $('pin-note').textContent = e.message; });
    form.scrollIntoView({block:'nearest'});
    e.name.focus();
}
$('pin-cancel').onclick = closePin;
$('pin-form').onsubmit = async ev => {
    ev.preventDefault();
    const choice = pinChoice, item = appsItem, e = ev.target.elements, submit = ev.target.querySelector('[type="submit"]');
    if (!choice || submit.disabled) return;
    submit.disabled = true;
    const {title, app} = choice, pin = {name:e.name.value.trim(), on_quit:e.on_quit.value};
    if (!title) Object.assign(pin, {kind:app.kind, app:app.app});
    try {
        await choice.drawing;
        if (pinChoice !== choice) return;
        // The PS5 takes pictures without transparency only; the manager makes the file from these pixels.
        const {data} = $('pin-icon').getContext('2d').getImageData(0, 0, 512, 512), rgb = new Uint8Array(512 * 512 * 3);
        for (let i = 0, o = 0; i < data.length; i += 4) { rgb[o++] = data[i]; rgb[o++] = data[i + 1]; rgb[o++] = data[i + 2]; }
        const body = [JSON.stringify(pin) + '\n', rgb];
        const r = await fetch('/api/' + (title ? `pins/${title}/edit` : archivePath(item,'pins')),
            {method:'POST', headers:{'X-InnerOS':'1','Content-Type':'application/octet-stream'}, body:new Blob(body)})
            .catch(() => { throw new Error('InnerOS isn’t answering.'); });
        if (!r.ok) throw Object.assign(new Error((await r.json()).error), {status:r.status});
        if (pinChoice === choice) closePin();
        pinsRendered = undefined;
        await refresh();
        notice(null, title ? 'Tile updated.' : 'Added to the PS5 dashboard.');
    } catch(err) { requestError(err); }
    finally { submit.disabled = managerBusy; }
};
/* One installation's USB devices page: what is plugged in, and its rules. */
let usbId, usbState, usbStatus, usbRules = [], usbInstalls = [], usbTimer, usbRendered, usbBusy = false;
let usbChoosing;    // the device whose ways of attaching are shown
// Saves run one after another, each on the rules the server has by then.
let usbSave = Promise.resolve();
const usbSlot = slot => `bus ${slot.replace('-', ', port ')}`;
// Many devices repeat the maker in the product string.
const usbName = ({vendor:v, product:p}) =>
    (v && p?.toLowerCase().startsWith(v.toLowerCase()) ? p : [v, p].filter(Boolean).join(' ')) || 'USB device';
const usbKinds = [[14,'Camera'], [8,'Storage drive'], [3,'Input device'], [1,'Audio device'], [224,'Wireless adapter'], [7,'Printer']];
const usbKind = d => usbKinds.find(([c]) => d.interfaces?.some(i => i.class === c))?.[1];
const usbMatches = ({match:m}, d) => m.slot !== undefined ? m.slot === d.slot :
    m.vid === d.vid && m.pid === d.pid && (m.serial === undefined || m.serial === d.serial);
const sameMatch = (a, b) => ['vid','pid','serial','slot'].every(k => a[k] === b[k]);
// The helper's reasons are short fragments; say each in a full sentence.
const usbReasons = {
    hub:'A hub. What is plugged into it is listed on its own.',
    'internal-radio':'The PS5’s own Bluetooth.',
    'bt-driver':'The PS5 is using it for Bluetooth.',
    'sony-hid':'A Sony input device the PS5 uses.',
    'sony-accessory-driver':'A Sony accessory the PS5 uses.',
    'no-perm-quirk':'The PS5 does not allow access to it.',
    'ps5-uplink':'The PS5’s network connection goes through it.',
    'radio-not-identified':'Not offered until the PS5’s own Bluetooth is identified.',
    'storage-mounted':'The PS5 is using this drive.',
    'claim-slots':'No room to attach another device. Detach one first.'
};
const usbReason = block => block.id === 'claim-failed' ? `Attaching failed: ${block.reason}. Unplug it and plug it in again to retry.` :
    usbReasons[block.id] || block.reason.charAt(0).toUpperCase() + block.reason.slice(1);
function usbOpen(item, opener) {
    usbId = item.id;
    usbRendered = usbChoosing = undefined;
    $('usb-name').textContent = item.name;
    $('usb-applies').textContent = '';
    for (const id of ['usb-devices', 'usb-rules', 'usb-excluded-list']) $(id).replaceChildren();
    for (const id of ['usb-run', 'usb-notice', 'usb-excluded', 'usb-no-rules']) $(id).hidden = true;
    $('usb-excluded').open = false;
    $('usb-plugged').hidden = $('usb-empty').hidden = false;
    $('usb-empty').textContent = 'Looking for USB devices…';
    showPanel('usb-panel', opener);
    refreshUsb();
    usbTimer = setInterval(refreshUsb, 2000);
}
function closeUsb() {
    clearInterval(usbTimer);
    usbTimer = undefined;
}
async function refreshUsb() {
    if (usbBusy) return;
    usbBusy = true;
    const id = usbId;
    try {
        const [state, status, installs] = await Promise.all([api('usb'), api('status'), api('installs')]);
        if (id !== usbId || panel.id !== 'usb-panel') return;
        const item = installs.find(i => i.id === id);
        if (!item || item.error) { showPanel('installations-panel'); return; }
        [usbState, usbStatus, usbInstalls] = [state, status, installs];
        usbRules = item.usb?.rules || [];
        renderUsb();
    } catch(e) {
        if (e.status === 401) requestError(e);
        else notice(e);
    } finally {
        usbBusy = false;
        // Another installation's page was opened meanwhile.
        if (id !== usbId && panel.id === 'usb-panel') refreshUsb();
    }
}
function changeRules(change, message) {
    const install = usbId;
    usbSave = usbSave.then(async () => {
        const {rules} = await api(`installs/${install}/usb`);
        change(rules);
        await api(`installs/${install}/usb`, {rules});
        if (usbId === install) {
            usbRules = rules;
            renderUsb();
        }
        notice(null, message);
    }).catch(e => {
        requestError(e);
        // A refused change stays in its control until the list is drawn again.
        usbRendered = undefined;
        for (const input of document.querySelectorAll('.usb-rule-name')) input.value = input.defaultValue;
        if (usbId === install && panel.id === 'usb-panel') renderUsb();
    });
}
// Device strings are the default name: at most 63 bytes, no control characters.
function usbRuleName(name) {
    let clean = '';
    for (const c of name.replace(/[\x00-\x1f\x7f]/g, ' ').trim()) {
        if (new TextEncoder().encode(clean + c).length > 63) break;
        clean += c;
    }
    return clean || 'USB device';
}
// Adds the rule, or turns on the one that already matches the same way.
function usbAttach(d, name, match) {
    const mounted = d.blocked?.id === 'storage-mounted';
    if (mounted && !confirm('The PS5 is using this drive. Giving it to Linux is like unplugging it from the PS5, and data the PS5 has not written yet may be lost. Attach it anyway?')) return;
    usbChoosing = undefined;
    const running = usbState.install === usbId;
    changeRules(rules => {
        let rule = rules.find(r => sameMatch(r.match, match));
        if (!rule) rules.push(rule = {name:usbRuleName(name), match});
        rule.enabled = true;
        if (mounted) rule.allow_mounted = true;
    }, running ? 'Rule saved.' : 'Saved. It attaches when this installation starts.');
}
function usbDetach(d) {
    const rules = usbRules.filter(r => r.enabled && usbMatches(r, d));
    const others = usbState.devices.filter(o => o.key !== d.key && !o.excluded && rules.some(r => usbMatches(r, o))).length;
    const attached = usbState.install === usbId && d.state === 'attached';
    if ((attached || others) && !confirm(`${attached ? `Give ${usbName(d)} back to the PS5` : `Stop attaching ${usbName(d)}`}? Its rules are turned off.` +
        (others ? ` This also affects ${others} other plugged-in device${others === 1 ? '' : 's'}.` : ''))) return;
    changeRules(list => {
        for (const r of list) if (usbMatches(r, d)) r.enabled = false;
    }, attached ? 'Device detached.' : 'Rules turned off.');
}
// Finds the rule again in the server's list, which another page may have changed.
function changeRule(rule, change, message) {
    const known = JSON.stringify(rule);
    changeRules(rules => {
        const i = rules.findIndex(r => JSON.stringify(r) === known);
        if (i < 0) throw new Error('The rules changed. Try again.');
        change(rules, i);
    }, message);
}
function usbText(tag, text, className) {
    const el = document.createElement(tag);
    el.textContent = text;
    if (className) el.className = className;
    return el;
}
function usbAction(key, label, fn, disabled) {
    const b = button(label, fn, disabled);
    b.dataset.key = key;
    return b;
}
// The ways a rule can pick this device up again.
function usbChoices(d) {
    const box = usbText('div', '', 'usb-choices');
    box.append(usbText('p', 'What should this installation attach?'));
    const mounted = d.blocked?.id === 'storage-mounted', full = usbRules.length >= 32;
    const port = usbSlot(d.slot), {exact, model, slot} = d.offer;
    for (const [kind, title, text, name, match] of [
        ['exact', 'This device only', `Recognised by serial number ${d.serial}, in any port.`, usbName(d), exact],
        ['model', `Any ${usbName(d)}`, 'Every device of this model, in any port.', usbName(d), model],
        ['slot', 'Whatever is in this port', `Anything plugged into ${port}.`, port.charAt(0).toUpperCase() + port.slice(1), slot]]) {
        if (!match) continue;
        const rule = usbRules.find(r => sameMatch(r.match, match));
        const added = rule?.enabled && !(mounted && !rule.allow_mounted);
        const choice = usbAction(`${d.key} ${kind}`, title, () => usbAttach(d, name, match), added || !rule && full);
        choice.append(usbText('small', added ? `${text} Already added.` : text));
        box.append(choice);
    }
    if (full) box.append(usbText('small', 'There are 32 rules, the most an installation can have. Delete one to add another.'));
    return box;
}
function usbDevice(d) {
    const row = usbText('li', '', 'usb-item'), head = usbText('div', '', 'usb-head'), about = usbText('div', '', 'usb-about');
    row.dataset.row = d.key;
    // The helper's matches and claims are those of the running installation.
    const running = usbState.install === usbId;
    const elsewhere = !running && usbState.install && (d.state === 'attached' || d.state === 'matched');
    const attached = running && d.state === 'attached';
    const matching = usbRules.filter(r => r.enabled && usbMatches(r, d));
    // Between sessions the helper has no rules, so it still reports a confirmed drive as blocked.
    const mounted = d.blocked?.id === 'storage-mounted', confirmed = mounted && matching.some(r => r.allow_mounted);
    const [label, style] =
        elsewhere ? [`Used by ${usbInstalls.find(i => i.id === usbState.install)?.name || usbState.install}`, 'running'] :
        attached ? matching.length ? ['Attached', 'complete'] : ['Detaching…', 'running'] :
        mounted && !confirmed ? ['In use by PS5', 'failed'] :
        d.state === 'error' ? ['Failed', 'failed'] :
        !matching.length ? ['Not attached'] :
        !running ? ['Attaches on start', 'running'] :
        d.blocked && !confirmed ? ['Waiting', 'failed'] : ['Attaching…', 'running'];
    const chip = usbText('span', label, 'state');
    if (style) chip.dataset.state = style;
    about.append(usbText('h3', usbName(d)), chip,
        usbText('small', [usbKind(d), usbSlot(d.slot), `ID ${d.vid}:${d.pid}`].filter(Boolean).join(' · ')));
    if (matching.length) {
        row.dataset.on = '';
        about.append(usbText('small', `Rule: ${matching.map(r => r.name).join(', ')}`));
    }
    if (d.blocked) about.append(usbText('p', confirmed ? 'The PS5 is using this drive. Your rule takes it anyway.' : usbReason(d.blocked), 'usb-reason'));

    const actions = usbText('div', '', 'actions'), open = usbChoosing === d.key;
    const chooser = text => {
        const b = usbAction(`${d.key} attach`, text, () => {
            usbChoosing = open ? undefined : d.key;
            renderUsb();
            if (!open) $('usb-devices').querySelector('.usb-choices button:not(:disabled)')?.focus();
        });
        b.setAttribute('aria-expanded', String(open));
        return b;
    };
    if (matching.length) {
        if (mounted && !confirmed) {
            const anyway = usbAction(`${d.key} mounted`, 'Attach anyway', () => usbAttach(d, matching[0].name, matching[0].match));
            anyway.className = 'primary';
            actions.append(anyway);
        }
        const another = chooser('Add rule');
        another.className = 'quiet';
        actions.append(another, usbAction(`${d.key} detach`, running ? 'Detach' : 'Don’t attach', () => usbDetach(d)));
    } else {
        const attach = chooser('Attach');
        attach.className = 'primary';
        actions.append(attach);
    }
    head.append(about, actions);
    row.append(head);
    if (open) row.append(usbChoices(d));
    return row;
}
function usbKept(d) {
    const row = usbText('li', '', 'usb-item');
    row.append(usbText('h3', usbName(d)), usbText('small', usbReason(d.excluded)));
    return row;
}
function usbRule(rule, index) {
    const row = usbText('li', '', 'usb-item'), head = usbText('div', '', 'usb-head'), about = usbText('div', '', 'usb-about');
    row.dataset.row = `rule ${index}`;
    if (rule.enabled) row.dataset.on = '';
    const input = document.createElement('input');
    input.value = input.defaultValue = rule.name;
    input.maxLength = 63;
    input.className = 'usb-rule-name';
    input.dataset.key = `${index} name`;
    input.setAttribute('aria-label', 'Rule name');
    input.onchange = () => {
        const name = input.value.trim() && usbRuleName(input.value);
        if (!name) input.value = rule.name;
        else changeRule(rule, (rules, i) => rules[i].name = name, 'Rule renamed.');
    };
    const {slot, serial, vid, pid} = rule.match;
    const matched = usbState.devices.filter(d => usbMatches(rule, d)), usable = matched.filter(d => !d.excluded);
    const what = slot !== undefined ? `Anything plugged into ${usbSlot(slot)}` :
        serial !== undefined ? `Only the device with serial number ${serial} (ID ${vid}:${pid}), in any port` :
        `Any ${matched.length ? usbName(matched[0]) : 'device'} (ID ${vid}:${pid}), in any port`;
    // With the helper off there is no list to match against.
    const now = !rule.enabled ? 'Off' : usbState.mode === 'off' ? '' :
        usable.length ? `Plugged in: ${usable.map(usbName).join(', ')}` :
        matched.length ? 'Only matches a device that stays with the PS5' : 'Nothing plugged in matches';
    about.append(input, usbText('small', what),
        usbText('small', [now, rule.allow_mounted && 'takes a drive the PS5 is using'].filter(Boolean).join(' · ')));
    const toggle = document.createElement('input');
    toggle.type = 'checkbox';
    toggle.className = 'switch';
    toggle.checked = rule.enabled;
    toggle.dataset.key = `${index} enabled`;
    toggle.setAttribute('aria-label', `${rule.name} enabled`);
    toggle.onchange = () => {
        const enabled = toggle.checked;
        changeRule(rule, (rules, i) => rules[i].enabled = enabled, enabled ? 'Rule enabled.' : 'Rule disabled.');
    };
    const remove = usbAction(`${index} delete`, 'Delete', () => {
        if (confirm(`Delete the rule "${rule.name}"?`)) changeRule(rule, (rules, i) => rules.splice(i, 1), 'Rule deleted.');
    });
    remove.className = 'danger';
    const actions = usbText('div', '', 'actions');
    actions.append(toggle, remove);
    head.append(about, actions);
    row.append(head);
    return row;
}
function usbSetText(el, text) {
    if (el.textContent !== text) el.textContent = text;
}
function renderUsb() {
    const s = usbState;
    // Operations on a stopped installation also report it as the active one.
    const running = usbStatus.busy && usbStatus.active === usbId && !usbStatus.operation;
    const run = $('usb-run');
    usbSetText(run, !running ? 'Not running' : usbStatus.phase === 'ready' ? 'Running' : 'Starting');
    run.dataset.state = running ? 'running' : '';
    run.hidden = false;
    usbSetText($('usb-applies'), !running ? 'Changes are saved and apply the next time it starts.' :
        s.enabled && s.included ? 'Changes apply at once.' : 'Changes are saved, but nothing attaches.');
    const message = !s.enabled ? 'USB devices are turned off in Settings. Rules can be edited, but nothing attaches.' :
        !s.included ? 'The USB helper (usbipd) is not included in this InnerOS bundle. Rules can be edited, but nothing attaches.' :
        s.error ? s.error :
        s.devices.some(d => d.excluded?.id === 'radio-not-identified') ?
            'Nothing can be attached: the PS5’s own Bluetooth radio was not found where it should be, so no device is safe to offer.' : '';
    usbSetText($('usb-notice-text'), message);
    $('usb-notice').hidden = !message;
    $('usb-settings').hidden = s.enabled;
    $('usb-plugged').hidden = !s.enabled || !s.included || Boolean(s.error);

    if (!s.devices.some(d => d.key === usbChoosing)) usbChoosing = undefined;
    const view = JSON.stringify([s.devices, s.mode, s.install, usbRules, usbChoosing,
        usbInstalls.find(i => i.id === s.install)?.name]);
    if (view === usbRendered) return;
    const focused = document.activeElement;
    // Not while a rule name is being typed.
    if (focused.matches('#usb-rules input:not(.switch)') && focused.value !== focused.defaultValue) return;
    usbRendered = view;
    const key = $('usb-panel').contains(focused) && focused.dataset.key;
    const rowKey = key && focused.closest('[data-row]').dataset.row;
    const offered = s.devices.filter(d => !d.excluded), kept = s.devices.filter(d => d.excluded);
    $('usb-devices').replaceChildren(...offered.map(usbDevice));
    usbSetText($('usb-empty'), s.mode === 'off' ? 'Looking for USB devices…' :
        'No devices to attach. Plug one into the PS5 and it appears here.');
    $('usb-empty').hidden = offered.length > 0;
    usbSetText($('usb-excluded').querySelector('summary'),
        kept.length === 1 ? '1 device stays with the PS5' : `${kept.length} devices stay with the PS5`);
    $('usb-excluded-list').replaceChildren(...kept.map(usbKept));
    $('usb-excluded').hidden = !kept.length;
    $('usb-rules').replaceChildren(...usbRules.map(usbRule));
    $('usb-no-rules').hidden = usbRules.length > 0;
    // Keep the controller's focus on the control it was on, or at least in its row.
    if (!key) return;
    const controls = Array.from($('usb-panel').querySelectorAll('[data-key]')).filter(el => !el.disabled);
    (controls.find(el => el.dataset.key === key) || controls.find(el => el.closest('[data-row]').dataset.row === rowKey))?.focus();
}
open();
