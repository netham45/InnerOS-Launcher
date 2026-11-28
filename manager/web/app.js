/* SPDX-License-Identifier: GPL-3.0-or-later */
'use strict';
const $ = id => document.getElementById(id);
let next = 0, socket, ready = false;
async function api(path, body) {
    const opts = body === undefined ? {} : {method: 'POST', headers: {'X-InnerOS':'1','Content-Type':'application/json'}, body: JSON.stringify(body)};
    const r = await fetch('/api/' + path, opts);
    if (r.status === 204) return null;
    const reply = await r.json();
    if (!r.ok) throw Object.assign(new Error(reply.error), {status:r.status});
    return reply;
}
function notice(error) { $('error').textContent = error ? error.message : ''; }
function logs() {
    socket = new WebSocket('ws://' + location.host + '/ws/logs?from=' + next);
    socket.onmessage = ev => {
        const l = JSON.parse(ev.data), view = $('logs');
        const follow = view.scrollHeight - view.scrollTop - view.clientHeight < 10;
        if (l.gap) { view.append(document.createTextNode('… earlier log lines were dropped …\n')); next = l.from; }
        else { view.append(document.createTextNode(`${l.source} ${l.level}: ${l.text}\n`)); next = l.seq + 1; }
        while (view.childNodes.length > 1000) view.firstChild.remove();
        if (follow) view.scrollTop = view.scrollHeight;
    };
    socket.onclose = () => { if (ready) setTimeout(logs, 1200); };
}
async function action(path) {
    try { await api(path, {}); notice(); await refresh(); }
    catch (e) { notice(e); }
}
function button(label, fn, disabled = false) {
    const b = document.createElement('button');
    b.type = 'button'; b.textContent = label; b.onclick = fn; b.disabled = disabled;
    return b;
}
const archivePath = (item, op) => `installs/${item.id}/${op}`;
const fields = (f, names) => Object.fromEntries(names.map(name => {
    const e = f.elements[name];
    return [name, e.type === 'checkbox' ? e.checked : ['number','range'].includes(e.type) ? e.valueAsNumber : e.value];
}));
const memory = ['system_ram_gib','vram_mib'];
const editNames = ['name','disk_gib','swap_gib',...memory,'extra_cmdline','ssh_forward'];
let editing;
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
function edit(item) {
    editing = item;
    const form = $('edit'), e = form.elements, values = editValues(item);
    e.disk_gib.min = values.disk_gib;
    e.vram_mib.max = 8192;
    for (const [k,v] of Object.entries(values)) {
        if (e[k].type === 'checkbox') e[k].checked = v; else e[k].value = v;
    }
    sliders(form); form.hidden = false; e.name.focus();
}
for (const id of ['edit','create']) $(id).oninput = () => sliders($(id));
$('edit-cancel').onclick = () => { $('edit').hidden = true; editing = null; };
$('edit').onsubmit = async ev => {
    ev.preventDefault();
    try {
        await api(archivePath(editing,'edit'),fields(ev.target,editNames));
        $('edit-cancel').click(); notice(); await refresh();
    } catch(e) { notice(e); }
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
        $('create').elements.profile.replaceChildren(...Object.keys(profiles).map(name => new Option(name,name)));
        profileChoice(); $('new-panel').hidden = false;
    } catch(e) { $('new-panel').hidden = true; }
}
$('create').elements.profile.onchange = profileChoice;
$('create').onsubmit = async ev => {
    ev.preventDefault();
    const f = ev.target, data = fields(f,['id','name','hostname','username','password','profile','location','disk_gib','swap_gib',...memory]);
    data.packages = f.elements.packages.disabled ? [] : [...new Set(f.elements.packages.value.trim().split(/\s+/).filter(Boolean))];
    f.elements.password.value = '';
    try { await api('installs',data); f.reset(); profileChoice(); sliders(f); $('new-panel').open = false; notice(); await refresh(); }
    catch(e) { notice(e); }
};
$('import').onsubmit = async ev => {
    ev.preventDefault();
    const form = ev.target, submit = form.querySelector('button');
    submit.disabled = true;
    try {
        const r = await fetch('/api/import',{method:'POST',headers:{'X-InnerOS':'1','Content-Type':'application/gzip'},body:form.elements.archive.files[0]});
        const o = await r.json();
        if (!r.ok) throw new Error(o.error);
        form.reset(); notice(); edit((await refresh()).find(i => i.id === o.id));
    } catch(e) { notice(e); }
    finally { submit.disabled = false; }
};
async function refresh() {
    const [ls, status] = await Promise.all([api('installs'), api('status')]);
    $('status').textContent = status.message || (status.busy ? `Running ${status.active}` : 'Idle');
    const view = $('installs');
    view.replaceChildren(...ls.map(item => {
        const row = document.createElement('p');
        const complete = item.status?.state === 'complete';
        row.textContent = item.error || `${item.name} (${item.distro.profile}) — ${item.status?.state || 'Unknown'}`;
        if (item.error) return row;
        if (item.status?.error) row.append(document.createTextNode(`: ${item.status.error}`));
        row.append(button('Run', () => action('run/' + item.id), !complete || status.busy || status.restart_required));
        row.append(button('Edit', () => edit(item),status.busy));
        row.append(button('Delete', () => {
            if (confirm(`Permanently delete ${item.name} and its disks?`)) action(archivePath(item,'delete'));
        },status.busy));
        if (complete) {
            row.append(button('Add to dashboard',() => action(archivePath(item,'dashboard')),status.busy));
            if (!status.busy) {
                const a = document.createElement('a');
                a.textContent = 'Export'; a.href = '/api/' + archivePath(item,'export'); a.download = `inneros-${item.id}.tar.gz`;
                row.append(a);
            }
        }
        const last = item.status?.last_session;
        if (last?.swap_step) {
            row.append(document.createTextNode(` Swap setup failed at ${last.swap_step} (errno ${last.swap_errno}). `));
            if (item.storage.swap_gib) row.append(button('Disable swap for this installation', async () => {
                try { await api(archivePath(item,'edit'),{...editValues(item),swap_gib:0}); notice(); await refresh(); }
                catch(e) { notice(e); }
            },status.busy));
        }
        if (status.active === item.id && status.pid > 0) {
            row.append(button('Shut down', () => action('shutdown')), button('Force shutdown', () => {
                if (confirm('Immediately halt the guest without waiting for it to shut down?')) action('force');
            }));
            const advanced = document.createElement('details'), summary = document.createElement('summary');
            summary.textContent = 'Emergency';
            advanced.append(summary, button('Kill', () => {
                if (confirm('Kill the foreground helper? A PS5 restart may be required and data may be lost.')) action('kill');
            }));
            row.append(advanced);
        }
        return row;
    }));
    if (!ls.length) view.textContent = 'No installations';
    return ls;
}
async function open() {
    try {
        const cfg = await api('settings');
        const f = $('settings').elements;
        f.bind.value = cfg.http.bind;
        f.wait.checked = cfg.streamer.wait;
        f.open_browser.checked = cfg.open_browser;
        $('autoload-setting').hidden = !cfg.autoload_available;
        $('autoload-offer').hidden = !cfg.autoload_available || cfg.autoload_offered;
        $('autoload').checked = cfg.autoload;
        $('token').textContent = cfg.token;
        $('login').hidden = true;
        $('manager').hidden = false;
        if (!profiles) await loadProfiles();
        await refresh();
        const deep = location.pathname.match(/^\/run\/([a-z0-9-]+)$/);
        if (deep && !ready) action('run/' + deep[1]);
        if (!ready) { ready = true; logs(); setInterval(() => refresh().catch(notice), 3000); }
    } catch(e) { if (e.status === 401) $('login').hidden = false; else notice(e); }
}
$('login').onsubmit = async ev => {
    ev.preventDefault();
    try { await api('login', {token:ev.target.elements.token.value}); ev.target.reset(); notice(); await open(); }
    catch(e) { notice(e); }
};
$('settings').onsubmit = async ev => {
    ev.preventDefault();
    const f = ev.target.elements;
    try { await api('settings', {bind:f.bind.value, wait:f.wait.checked, open_browser:f.open_browser.checked}); notice(); }
    catch(e) { notice(e); }
};
async function autoload(enable) {
    try {
        await api('settings/autoload',{enable});
        $('autoload').checked = enable;
        $('autoload-offer').hidden = true;
        notice();
    } catch(e) { $('autoload').checked = !enable; notice(e); }
}
$('autoload-yes').onclick = () => autoload(true);
$('autoload-no').onclick = () => autoload(false);
$('autoload').onchange = ev => {
    const checked = ev.target.checked;
    if (checked && !confirm('Enable the Payload Manager autoload list, including InnerOS?')) ev.target.checked = false;
    else autoload(checked);
};
$('rotate').onclick = async () => {
    if (!confirm('Regenerate the access token? Other LAN viewers will have to sign in again.')) return;
    try { $('token').textContent = (await api('settings/token', {})).token; notice(); }
    catch(e) { notice(e); }
};
open();
