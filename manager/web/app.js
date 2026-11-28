/* SPDX-License-Identifier: GPL-3.0-or-later */
'use strict';
const $ = id => document.getElementById(id);
let next = 0, socket, polling, deepLinkHandled = false;
let panel = $('installations-panel'), panelOpener, editing, snapshot;
let noticeTimer;
const startup = $('startup-menu');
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
    startup.open = false;
    if (panel.id === 'create-panel' && panel.id !== id) $('create').elements.password.value = '';
    if (panel.id === id) return;
    panel.hidden = true;
    panel = $(id);
    panel.hidden = false;
    notice();
    if (id === 'installations-panel') {
        const target = panelOpener;
        panelOpener = null;
        if (target?.isConnected && !target.closest('[hidden]') && !target.disabled) target.focus();
        else $('installations-title').focus();
    } else {
        panelOpener = opener;
        panel.querySelector('h1').focus();
        if (id === 'logs-panel') $('logs').scrollTop = $('logs').scrollHeight;
    }
}
for (const trigger of document.querySelectorAll('[data-panel]'))
    trigger.onclick = () => showPanel(trigger.dataset.panel, trigger);
for (const back of document.querySelectorAll('[data-back]'))
    back.onclick = () => showPanel('installations-panel');
document.addEventListener('click', ev => {
    if (startup.open && !startup.contains(ev.target)) startup.open = false;
});
document.addEventListener('keydown', ev => {
    if (ev.key === 'Escape' && startup.open) {
        startup.open = false;
        startup.querySelector('summary').focus();
    }
});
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
const memory = ['system_ram_gib','vram_mib'];
const editNames = ['name','disk_gib','swap_gib',...memory,'extra_cmdline','ssh_forward'];
function sliders(f) {
    const e = f.elements;
    e.vram_mib.max = Math.min(8192, 10752 - 1024 * e.system_ram_gib.valueAsNumber);
    if (e.vram_mib.valueAsNumber > Number(e.vram_mib.max)) e.vram_mib.value = e.vram_mib.max;
    for (const k of memory) e[k].nextElementSibling.value = e[k].value;
}
function editValues(item) {
    return {
        name:item.name, disk_gib:item.storage.disk_gib, swap_gib:item.storage.swap_gib,
        system_ram_gib:item.memory.system_ram_gib, vram_mib:item.memory.vram_mib,
        extra_cmdline:item.boot.extra_cmdline, ssh_forward:item.network.ssh_forward
    };
}
function edit(item, opener) {
    editing = item;
    const form = $('edit'), e = form.elements, values = editValues(item);
    e.disk_gib.min = values.disk_gib;
    e.vram_mib.max = 8192;
    for (const [k,v] of Object.entries(values)) {
        if (e[k].type === 'checkbox') e[k].checked = v; else e[k].value = v;
    }
    $('edit-name').textContent = item.name;
    sliders(form);
    showPanel('edit-panel', opener);
}
for (const id of ['edit','create']) $(id).oninput = () => sliders($(id));
$('edit').onsubmit = async ev => {
    ev.preventDefault();
    try {
        await api(archivePath(editing,'edit'),fields(ev.target,editNames));
        await refresh();
        if (panel.id === 'edit-panel') showPanel('installations-panel');
        notice(null, 'Installation saved.');
    } catch(e) { requestError(e); }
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
    const f = ev.target, data = fields(f,['id','name','hostname','username','password','profile','location','disk_gib','swap_gib',...memory]);
    data.packages = f.elements.packages.disabled ? [] : [...new Set(f.elements.packages.value.trim().split(/\s+/).filter(Boolean))];
    try {
        await api('installs',data);
        f.reset(); profileChoice(); sliders(f);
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
    return {bazzite:'Bazzite', debian:'Debian', fedora:'Fedora', kubuntu:'Kubuntu', ubuntu:'Ubuntu'}[profile] || profile;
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
    state.dataset.state = phase;
    state.textContent = {complete:'Ready', running:'Running', pending:'Not installed', failed:'Failed'}[phase] || phase;
    const warnings = [item.error || item.status?.error];
    const last = item.status?.last_session;
    if (last?.swap_step) warnings.push(`Swap setup failed at ${last.swap_step} (errno ${last.swap_errno}).`);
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
        const run = button('Run', () => action('run/' + item.id), !complete || status.busy || status.restart_required);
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
        if (last?.swap_step && item.storage.swap_gib) more.append(button('Disable swap', async () => {
            try {
                await api(archivePath(item,'edit'),{...editValues(item),swap_gib:0});
                await refresh(); notice(null, 'Swap disabled.');
            } catch(e) { requestError(e); }
        }, status.busy));
        const remove = button('Delete installation', () => {
            if (confirm(`Permanently delete ${item.name} and its disks?`)) action(archivePath(item,'delete'), 'Installation deleted.');
        }, status.busy);
        remove.className = 'danger';
        more.append(remove);
    }
    actions.append(more);
    return row;
}

async function refresh() {
    const [ls, status] = await Promise.all([api('installs'), api('status')]);
    // Avoid replacing a focused action on every poll.
    const rendered = JSON.stringify([ls,status]);
    if (rendered === snapshot) return ls;
    snapshot = rendered;
    $('status').textContent = status.message || (status.busy ? (status.active ? `Running ${status.active}` : 'Busy') :
        status.restart_required ? 'PS5 restart required' : 'Ready');
    $('status').parentElement.dataset.state = status.busy || status.restart_required ? 'active' : 'ready';
    const view = $('installs'), focused = document.activeElement;
    const current = focused.closest('[data-install]');
    const expanded = new Set(Array.from(view.querySelectorAll('details[open]'), d => d.closest('[data-install]').dataset.install));
    view.replaceChildren(...ls.map(item => card(item,status,expanded.has(item.id))));
    $('empty-installs').hidden = ls.length > 0;
    // An edit view may be open while the corresponding card is replaced.
    const replacement = old => {
        const id = old.closest('[data-install]').dataset.install;
        const row = Array.from(view.children).find(el => el.dataset.install === id);
        if (!row) return $('installations-title');
        return Array.from(row.querySelectorAll('[data-action]')).find(el => el.dataset.action === old.dataset.action && !el.disabled)
            || row.querySelector('.primary:not([disabled])') || row.querySelector('h2');
    };
    if (panelOpener?.closest('[data-install]') && !panelOpener.isConnected) panelOpener = replacement(panelOpener);
    if (current) replacement(focused).focus();
    return ls;
}
function signIn() {
    clearInterval(polling);
    polling = null;
    if (socket) socket.close();
    $('manager').hidden = $('toolbar').hidden = true;
    $('loading').hidden = true;
    $('login-panel').hidden = false;
    if (panel.id !== 'installations-panel') showPanel('installations-panel');
    $('token').textContent = '';
    $('login').elements.token.focus();
}
function requestError(error) {
    if (error.status === 401) {
        if ($('login-panel').hidden) signIn();
        notice(new Error('Your session ended. Enter the current code to connect again.'));
    } else notice(error);
}
async function open() {
    try {
        const cfg = await api('settings');
        const f = $('settings').elements;
        f.bind.checked = cfg.http.bind === '0.0.0.0';
        f.wait.checked = cfg.streamer.wait;
        $('wait-seconds').textContent = cfg.streamer.wait_s;
        f.open_browser.checked = cfg.open_browser;
        startup.hidden = !cfg.autoload_available;
        $('startup-dot').hidden = $('autoload-no').hidden = cfg.autoload_offered;
        $('autoload').checked = cfg.autoload;
        $('token').textContent = cfg.token;
        $('rotate').hidden = !cfg.can_rotate_token;
        const wasSigningIn = !$('login-panel').hidden;
        $('login-panel').hidden = $('loading').hidden = true;
        $('manager').hidden = $('toolbar').hidden = false;
        if (wasSigningIn) $('installations-title').focus();
        if (!profiles) await loadProfiles();
        await refresh();
        const deep = location.pathname.match(/^\/run\/([a-z0-9-]+)$/);
        if (deep && !deepLinkHandled) {
            deepLinkHandled = true;
            action('run/' + deep[1]);
        }
        if (!polling) {
            polling = setInterval(() => refresh().catch(requestError), 3000);
            logs();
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
$('settings').onsubmit = async ev => {
    ev.preventDefault();
    const f = ev.target.elements;
    try {
        await api('settings', {bind:f.bind.checked ? '0.0.0.0' : '127.0.0.1', wait:f.wait.checked, open_browser:f.open_browser.checked});
        notice(null, 'Settings saved.');
    } catch(e) { requestError(e); }
};
async function autoload(enable, previous) {
    try {
        await api('settings/autoload',{enable});
        $('autoload').checked = enable;
        $('startup-dot').hidden = $('autoload-no').hidden = true;
        startup.open = false;
        startup.querySelector('summary').focus();
        notice(null, enable ? 'Payload Manager autoload enabled.' : 'Payload Manager autoload disabled.');
    } catch(e) { $('autoload').checked = previous; requestError(e); }
}
$('autoload-no').onclick = () => autoload(false, $('autoload').checked);
$('autoload').onchange = ev => {
    const checked = ev.target.checked;
    if (checked && !confirm('Enable the Payload Manager autoload list, including InnerOS?')) ev.target.checked = false;
    else autoload(checked, !checked);
};
$('rotate').onclick = async () => {
    if (!confirm('Generate a new access code? Other devices will have to connect again.')) return;
    try { $('token').textContent = (await api('settings/token', {})).token; notice(null, 'New access code generated.'); }
    catch(e) { requestError(e); }
};
open();
