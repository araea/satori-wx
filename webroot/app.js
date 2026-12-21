// 知言管理页：先回答「好了没有、卡在哪、下一步做什么」，再给连接信息、设置、运行控制、更新与诊断。
// 活数据拿不到时绝不把「在线」当成现在的结论；同一微信进程里最近一次应答或模块发布的状态文件，
// 只在微信被冻结、服务暂停的这段时间里沿用，并且明说是暂停中。
import {
  ctl, fromB64, toB64, parseJson, h, icon, setText, section, note, group, item, switchItem, button, iconButton,
  barButton, hero as makeHero, stepper, dataList, snack, confirmDialog, copy, topBar, poll, duration, ago, updates,
} from './kit.js';

const DEFAULT_PORT = 5601;
const PAUSE_GRACE_MS = 30_000;
const OLD_MODULE_PROBE_MS = 16 * 60_000;

// ---------------------------------------------------------------- 配置（与 native/server.cpp 的 ReadConfig 判得一样）

const TOKEN_RE = /^[A-Za-z0-9_-]{32,128}$/;

function parseConf(text) {
  if (text == null) return { error: '配置文件不存在' };
  if (new TextEncoder().encode(text).length > 1023) return { error: '配置文件超过 1023 字节' };
  let port = null, token = null;
  const seen = new Set();
  for (const raw of text.split('\n')) {
    const line = raw.endsWith('\r') ? raw.slice(0, -1) : raw;
    if (!line || line[0] === '#') continue;
    const eq = line.indexOf('=');
    const key = eq < 0 ? line : line.slice(0, eq);
    const value = eq < 0 ? '' : line.slice(eq + 1);
    if (seen.has(key)) return { error: `「${key}」重复出现` };
    seen.add(key);
    if (key === 'token') {
      if (!TOKEN_RE.test(value)) return { error: '令牌须为 32–128 位英文字母、数字、- 或 _' };
      token = value;
    } else if (key === 'port') {
      if (!/^\d+$/.test(value) || +value < 1024 || +value > 65535) return { error: '端口须为 1024–65535 的整数' };
      port = +value;
    } else if (key === 'send') {
      // 已取消的开关：值仍须是 on 或 off，但不起作用。
      if (value !== 'on' && value !== 'off') return { error: 'send 只能是 on 或 off' };
    } else if (key !== 'send_allow') {
      return { error: `无法识别的设置「${key.length > 24 ? key.slice(0, 24) + '…' : key}」` };
    }
  }
  if (token == null) return { error: '缺少令牌（token）' };
  return { port: port ?? DEFAULT_PORT, token };
}

function newToken() {
  const bytes = crypto.getRandomValues(new Uint8Array(32));
  return Array.from(bytes, (b) => b.toString(16).padStart(2, '0')).join('');
}

// ---------------------------------------------------------------- 一次检查

/** 由 ctl.sh probe 的输出得到的快照，外加跨次检查才知道的事（连续失败的起点、同一进程里最近一次应答）。 */
const S = { checked: false, restarting: false, bridge: true, d: null, conf: null, confError: '', status: null, meta: null,
  http: 0, failure: '', failSince: 0, carried: null, published: null, wechatVersion: '', wechatCode: '',
  android: '', androidSdk: '', installed: true, now: 0 };

function readProbe(r) {
  const p = r.kv;
  S.checked = true;
  S.bridge = r.bridge;
  if (!r.bridge || (p.module === undefined && p.version === undefined)) {
    S.d = null; S.conf = null; S.confError = ''; S.status = null; S.meta = null;
    S.http = 0; S.failure = ''; S.failSince = 0; S.carried = null; S.published = null;
    S.wechatVersion = ''; S.wechatCode = ''; S.android = ''; S.androidSdk = '';
    return p;
  }
  S.d = {
    module: p.module === '1', disabled: p.disabled === '1', removing: p.removing === '1', updatePending: p.update === '1',
    version: p.version || '', updateVersion: p.update_version || '', enabled: p.enabled !== '0',
    pid: Number(p.pid) || 0, frozen: p.frozen === '1' && Number(p.pid) > 0, authed: !!p.auth && p.auth !== '0',
    guard: p.guard || '', guardReason: p.guard_reason || '', guardWatch: p.guard_watch === '1',
    guardRunning: p.guard_running === '1', guardRestarts: Number(p.guard_restarts_1h) || 0,
    so: p.so !== '0', zygisk: p.zygisk || '',
  };
  const conf = parseConf(fromB64(p.conf));
  S.conf = conf.error ? null : conf;
  S.confError = conf.error || '';
  S.installed = p.installed === '1';
  S.wechatVersion = p.wechat_version || '';
  S.wechatCode = p.wechat_version_code || '';
  S.android = p.android_version || '';
  S.androidSdk = p.android_sdk || '';
  S.http = Number(p.http) || 0;
  S.failure = p.curl === '7' ? 'refused' : p.curl === '28' ? 'timeout' : p.http ? 'other' : '';
  S.status = S.http === 200 ? parseJson(fromB64(p.status)) : null;
  S.meta = S.http === 200 ? parseJson(fromB64(p.meta)) : null;
  S.published = parseJson(fromB64(p.published));
  S.now = (Number(p.now) || 0) * 1000 || Date.now();
  if (S.status) {
    S.failSince = 0;
    S.carried = { pid: S.d.pid, status: S.status, meta: S.meta };
  } else if (!S.failSince) {
    S.failSince = S.now;
  }
  return p;
}

const serving = () => S.http === 200 && !!S.status;
const guardPaused = () => S.d?.guard === 'PAUSED';
const port = () => S.conf?.port ?? DEFAULT_PORT;

/** 模块发布的状态，仅当它属于眼下这个微信进程（pid 对得上）。 */
function published() {
  const p = S.published;
  return p && S.d && S.d.pid > 0 && p.pid === S.d.pid ? p : null;
}

function carried() {
  return !serving() && S.carried && S.d && S.d.pid > 0 && S.carried.pid === S.d.pid;
}

const statusView = () => (serving() ? S.status : carried() ? S.carried.status : null);
const metaView = () => (serving() ? S.meta : carried() ? S.carried.meta : null);
const known = () => !!statusView() || !!published();

function paused() {
  if (S.d?.frozen) return true;
  return S.failure === 'timeout' && known() && (S.failSince <= 0 || S.now - S.failSince < PAUSE_GRACE_MS);
}

function sendState() {
  const status = statusView();
  const send = status?.send;
  if (send) {
    if (send.state) return send.state;
    if (send.dispatcher) return 'ready';
    if (send.resolved) return 'waiting';
    return (status.keepalive?.uptime_ms || 0) > OLD_MODULE_PROBE_MS ? 'incompatible' : 'unready';
  }
  return published()?.send?.state || '';
}

function login() {
  const logins = metaView()?.logins;
  for (const l of logins || []) if (l && l.status === 1 && l.user) return l;
  if (serving()) return null;
  const who = published()?.login;
  if (!who || !(who.online > 0) || !who.id) return null;
  return { status: 1, user: { id: who.id, name: who.name, nick: who.name } };
}

const displayName = (l) => (l ? l.user.nick || l.user.name || '' : '');

/** 运行中的服务监听的端口与文件里的不同：新端口还没生效。 */
function portPending() {
  const p = published();
  return !!(p && S.conf && p.listening && p.port && p.port !== S.conf.port);
}

function state() {
  if (!S.checked) return 'checking';
  if (S.restarting) return 'restarting';
  const d = S.d;
  if (!d) return S.bridge ? 'probe-failed' : 'no-root';
  if (!d.module) return d.updatePending ? 'module-pending' : 'no-module';
  if (d.disabled || d.removing) return 'module-off';
  if (!d.enabled) return 'switched-off';
  if (!S.conf) return 'config-bad';
  if (!d.so) return 'module-broken';
  if (serving()) {
    if (login()) return sendState() === 'incompatible' ? 'ready-no-send' : 'ready';
    return d.authed ? 'account-unseen' : 'logged-out';
  }
  if (S.http === 401 || S.http === 403 || portPending()) return 'config-pending';
  if (!S.installed) return 'no-wechat';
  if (d.pid <= 0) return 'wechat-stopped';
  if (d.zygisk === 'missing') return 'not-injected';
  if (paused()) return 'wechat-frozen';
  return 'service-down';
}

// ---------------------------------------------------------------- 动作

async function act(args, fail, done) {
  const r = await ctl(...args);
  if (!r.ok || r.kv.error) snack(r.kv.error || fail);
  else if (done) snack(done);
  refresh();
  return r;
}

const openWeChat = () => act(['open'], '没能打开微信');
const wechatSettings = () => act(['app-settings'], '没能打开应用详情');
const notifySettings = () => act(['notify-settings'], '没能打开通知设置');

async function restartWeChat() {
  if (S.restarting) return;
  S.restarting = true;
  render();
  await ctl('restart');
  setTimeout(() => { S.restarting = false; refresh(); }, 3000);
}

const setGuard = (on) => act(['guard', on ? 'start' : 'stop'], on ? '保活看守没有开启' : '保活看守没有暂停',
  on ? '保活看守已开启' : '保活看守已暂停');

async function stopWeChat() {
  if (await confirmDialog({ title: '停止保活并关闭微信？', body: '看守会转为暂停，微信被强行停止；之后不会自动拉起，直到重新开启看守。',
    ok: '关闭微信', danger: true })) {
    act(['guard', 'kill'], '看守没有响应', '微信已关闭，看守已暂停');
  }
}

const setEnabled = (on) => act(['set-enabled', on ? '1' : '0'], '没能写入模块开关', on ? '模块已开启' : '模块已关闭');

function copyYaml() {
  return copy(`plugins:
  server:
    port: 5140
    selfUrl: 'http://127.0.0.1:5140'
  assets-local: {}
  adapter-satori:
    endpoint: 'http://127.0.0.1:${port()}'
    token: '${S.conf?.token || ''}'`, 'Koishi 接入配置');
}

const copyDiagAction = { label: '复制诊断', icon: 'copy', kind: 'tonal', run: () => copy(report(), '诊断报告') };
const copyYamlAction = { label: '复制接入配置', icon: 'copy', kind: 'tonal', run: copyYaml };

// ---------------------------------------------------------------- 结论

function noticeInfo(hz) {
  const keep = hz?.keepalive;
  if (!keep) return { value: '—', tone: 'neutral', issue: '' };
  const detail = String(keep.notify || '');
  if (!keep.enabled) return { value: '保活未启用', tone: 'neutral', issue: '' };
  if (detail === 'posted' && keep.notification !== false) return { value: '已显示', tone: 'ok', issue: '' };
  if (detail === 'pending') return { value: '已请求显示，等待系统确认', tone: 'ok', issue: '' };
  if (keep.notifications_enabled === false || detail === 'disabled') return { value: '微信通知权限关闭', tone: 'warn', issue: 'permission' };
  if (detail === 'channel-blocked' || keep.channel === false) return { value: '知言通知渠道关闭或不可用', tone: 'warn', issue: 'channel' };
  if (detail === 'channel-unavailable') return { value: '知言通知渠道不可用', tone: 'warn', issue: 'channel' };
  if (detail === 'unavailable') return { value: '系统通知服务不可用', tone: 'warn', issue: 'unknown' };
  if (['builder-failed', 'build-failed', 'notify-failed'].includes(detail)) return { value: '通知发送失败', tone: 'warn', issue: 'unknown' };
  if (keep.notification === true) return { value: '已显示', tone: 'ok', issue: '' };
  return { value: '未显示', tone: 'warn', issue: 'unknown' };
}

function noticeAlertText(issue) {
  if (issue === 'permission') return '微信的通知权限被关闭，知言的常驻状态通知无法显示。允许微信发送通知后，通知会在下一次保活检查时自动补发。';
  if (issue === 'channel') return '知言的通知渠道「知言服务状态」被关闭或不可用。打开系统通知设置，启用该渠道即可恢复。';
  if (issue === 'unknown') return '常驻状态通知当前未显示。检查微信的通知权限与「知言服务状态」渠道后，通知会自动补发。';
  return '常驻状态通知当前未显示。';
}

function heroLine() {
  const st = state();
  const d = S.d;
  const A = {
    open: { label: '打开微信', icon: 'open', kind: 'filled', run: openWeChat },
    restart: { label: '重新启动微信', icon: 'restart', kind: 'tonal', run: restartWeChat },
    settings: { label: '后台运行设置', icon: 'settings', kind: 'tonal', run: wechatSettings },
    guard: { label: '开启保活看守', icon: 'shield', kind: 'filled', run: () => setGuard(true) },
    on: { label: '开启模块', icon: 'power', kind: 'filled', run: () => setEnabled(true) },
    fix: { label: '前往设置', icon: 'settings', kind: 'filled', run: () => jumpTo('connection') },
  };
  switch (st) {
    case 'checking': return { tone: 'neutral', title: '正在检查', detail: '正在连接微信里的知言服务…' };
    case 'restarting': return { tone: 'neutral', title: '正在重新启动微信', detail: '新设置随微信启动生效；服务恢复后，客户端会自动重连。' };
    case 'no-root': return { tone: 'error', title: '需要在 root 管理器里打开', detail: '这个页面通过 KernelSU / APatch 的模块网页界面执行 root 命令；在模块列表里点知言打开它。' };
    case 'probe-failed': return { tone: 'error', title: '读取模块状态失败', detail: 'root 命令已经执行，但没有读到模块信息。重新打开管理页；若仍失败，检查模块目录 /data/adb/modules/satori_wx 是否完整。' };
    case 'module-pending': return { tone: 'warning', title: '重启手机后启用', detail: '知言模块已经刷入，重启手机后生效。' };
    case 'no-module': return { tone: 'error', title: '没有安装知言模块', detail: '用 KernelSU 或 Magisk 刷入知言模块包（satori-wx-server），然后重启手机。模块依赖 Zygisk。' };
    case 'module-off': return d.removing
      ? { tone: 'warning', title: '模块将被卸载', detail: '知言模块已标记为卸载，重启手机后移除。要保留它，在模块列表里撤销卸载。' }
      : { tone: 'warning', title: '模块已停用', detail: '在模块列表里重新启用知言，然后重启手机。' };
    case 'switched-off': return { tone: 'neutral', title: '已关闭', detail: '模块开关已关闭：不监听端口、不显示通知、不保活。关闭微信不会受影响。', actions: [A.on] };
    case 'config-bad': return { tone: 'error', title: '配置文件无效', detail: `${S.confError || '配置无法读取'}。服务端不会启动；在下面的设置里重新保存一次即可修复。`, actions: [A.fix] };
    case 'module-broken': return { tone: 'error', title: '模块文件缺失', detail: '模块目录里的 zygisk/arm64-v8a.so 不见了或无法读取。重新刷入完整的 satori-wx-server 模块包，然后重启手机。', actions: [copyDiagAction] };
    case 'no-wechat': return { tone: 'error', title: '没有安装微信', detail: '知言运行在微信里，请先安装微信。' };
    case 'wechat-stopped': return { tone: 'warning', title: '微信没有在运行', detail: '知言服务随微信启动。系统在后台回收了微信时，服务也会一起停下。打开微信后服务随之恢复。', actions: [A.open] };
    case 'not-injected': return {
      tone: 'error', title: '模块未被加载',
      detail: '微信在运行，但 Zygisk Next 的已加载列表里没有知言。请确认 Zygisk Next 已安装并启用、模块作用域包含微信、知言模块处于启用状态，然后重启手机后再试。',
      actions: [A.restart, copyDiagAction],
    };
    case 'wechat-frozen': {
      const name = displayName(login());
      const title = d.frozen ? '微信被系统冻结了' : '服务暂时没有回应';
      const detail = d.frozen
        ? `微信退到后台后被系统冻结，知言服务随之暂停${name ? `，冻结前已登录「${name}」` : ''}。有新消息、或你打开微信时，系统会唤醒它，服务随即恢复；这期间客户端的请求会等一等。`
        : `微信在运行，知言服务之前一直正常${name ? `（已登录「${name}」）` : ''}，但这会儿没有应答——多半是刚被系统冻结或正在解冻，几秒内会恢复。超过半分钟还没恢复，这里会改成提示重新启动微信。`;
      return guardPaused()
        ? { tone: 'warning', title, detail: detail + '保活看守已暂停，开启后它会在微信被冻结的瞬间解冻。', actions: [A.open, A.guard] }
        : { tone: 'warning', title, detail: detail + '要减少被冻结，在微信的应用详情里允许它后台运行（「耗电管理」一项）。', actions: [A.open, A.settings] };
    }
    case 'service-down': return { tone: 'error', title: '服务没有响应',
      detail: d.updatePending ? '模块更新已经刷入但还没生效。重启手机后再试。'
        : `微信在运行，但端口 ${port()}${S.failure === 'refused' ? ' 拒绝连接（服务没有启动）。' : ' 没有回应。'}刚刷入模块时需要重启手机；若重启微信仍未恢复，请检查 Zygisk Next 是否已启用应用模块。`,
      actions: [A.restart, copyDiagAction] };
    case 'config-pending': return { tone: 'warning', title: '新设置尚未生效', detail: '服务仍在使用旧的端口或令牌。重新启动微信后生效；客户端也要换成新的设置。', actions: [A.restart] };
    case 'account-unseen': return { tone: 'error', title: '服务没认出已登录的账号', detail: '微信里已经登录，但知言模块读不到账号身份——微信改了登录信息的存放位置。在模块修好之前，客户端收不到消息、也发不出去。复制诊断报告可以帮助排查。', actions: [copyDiagAction] };
    case 'logged-out': return { tone: 'warning', title: '等待登录微信', detail: '服务已就绪。在微信里登录账号后，客户端就能收到消息。', actions: [A.open] };
    case 'ready-no-send': {
      const name = displayName(login());
      const v = serviceVersion();
      const ver = S.wechatVersion ? `微信 ${S.wechatVersion}${S.wechatCode ? `（${S.wechatCode}）` : ''}` : '当前微信版本';
      return { tone: 'warning', title: '可以接收，暂不能发送',
        detail: `${name ? `已登录「${name}」。` : '微信已登录。'}${ver} 的发送入口与知言模块${v && v !== '?' ? `（v${v}）` : ''}的适配不一致，发送、撤回、拍一拍、群管理等操作暂时不可用；接收消息不受影响。等模块适配这个微信版本后恢复。`,
        actions: [copyDiagAction] };
    }
    default: {
      const name = displayName(login());
      const clients = Number(statusView()?.keepalive?.clients ?? published()?.clients ?? 0);
      return { tone: 'success', title: '服务就绪',
        detail: `${name ? `已登录「${name}」。` : '微信已登录。'}${clients ? `当前有 ${clients} 个 Satori 客户端已接入。` : '客户端可以收发消息。'}`,
        actions: [copyYamlAction] };
    }
  }
}

function serviceVersion() {
  return statusView()?.version || published()?.version || '?';
}

const STEP_TONE = { ok: 'ok', wait: 'wait', fail: 'fail', unknown: 'info' };

function steps() {
  const st = state();
  if (['switched-off', 'checking', 'restarting', 'no-root', 'probe-failed', 'config-bad'].includes(st)) {
    return ['unknown', 'unknown', 'unknown', 'unknown'];
  }
  const d = S.d, on = serving(), isPaused = st === 'wechat-frozen';
  const wechat = !S.installed ? 'fail' : on ? 'ok' : d.frozen || isPaused ? 'wait' : d.pid > 0 ? 'ok' : 'wait';
  const service = on ? 'ok' : st === 'config-pending' ? 'wait' : isPaused ? 'wait'
    : ['wechat-stopped', 'no-wechat'].includes(st) ? 'unknown' : 'fail';
  const k = on || (isPaused && known());
  const l = k ? login() : null;
  const account = !k ? 'unknown' : l ? (isPaused ? 'wait' : 'ok') : on ? (d.authed ? 'fail' : 'wait') : 'unknown';
  let send = { ready: 'ok', waiting: 'wait', unready: 'wait', incompatible: 'fail' }[k ? sendState() : ''] || 'unknown';
  if (isPaused && send === 'ok') send = 'wait';
  return [wechat, service, account, send];
}

function stepValues() {
  const st = state();
  const d = S.d;
  if (st === 'switched-off') return [!S.installed ? '未安装' : d.pid > 0 ? '运行中' : '没有在运行', '模块已关闭', '—', '—'];
  if (st === 'checking' || st === 'restarting') return ['检查中', '检查中', '检查中', '检查中'];
  if (st === 'no-root' || st === 'probe-failed') return ['未知', '未知', '未知', '未知'];
  const on = serving(), isPaused = st === 'wechat-frozen';
  const v = S.wechatVersion ? ` · ${S.wechatVersion}` : '';
  const wechat = !S.installed ? '未安装' : on ? `运行中${v}`
    : isPaused ? `运行中${v}${d.frozen ? ' · 后台被系统冻结' : ' · 暂时没有应答'}` : d.pid > 0 ? `运行中${v}` : '没有在运行';
  let service;
  if (on) {
    const up = S.status.keepalive?.uptime_ms || 0;
    service = `v${S.status.version || '?'}${up >= 60_000 ? ` · ${duration(up)}` : ''}`;
  } else if (st === 'config-pending') service = '在运行，新设置待生效';
  else if (st === 'no-module' || st === 'module-pending') service = '模块未安装';
  else if (st === 'module-off') service = '模块已停用';
  else if (st === 'module-broken') service = '模块原生库缺失';
  else if (st === 'not-injected') service = '模块未被 Zygisk 加载';
  else if (st === 'config-bad') service = '配置无效，不会启动';
  else if (st === 'wechat-stopped' || st === 'no-wechat') service = '随微信启动';
  else if (isPaused) service = known() ? (d.frozen ? `已暂停 · v${serviceVersion()}` : `无应答 · v${serviceVersion()}`)
    : d.frozen ? '随微信冻结而暂停' : '暂时没有应答';
  else service = `端口 ${port()}${S.failure === 'refused' ? ' 拒绝连接' : ' 没有回应'}`;
  const k = on || (isPaused && known());
  const l = k ? login() : null;
  const account = !k ? '—' : !l ? (on ? (d.authed ? '已登录，未识别' : '未登录') : '—')
    : (displayName(l) || l.user.id);
  return [wechat, service, account, sendText(k)];
}

function sendText(k) {
  switch (k ? sendState() : '') {
    case 'ready': return '就绪';
    case 'waiting': return '等待微信网络层';
    case 'unready': return '发送功能未就绪（可能与当前微信版本不兼容）';
    case 'incompatible': return `与微信${S.wechatVersion ? ' ' + S.wechatVersion : ''} 不兼容，暂不能发送`;
    default: return '—';
  }
}

function reason(error) {
  if (error === 'empty target or content') return '目标或内容为空';
  if (error === 'JavaVM unavailable') return '微信运行环境未就绪';
  if (error.startsWith('network dispatcher unavailable')) return '微信网络层未就绪';
  if (error.startsWith('dispatch rejected')) return '微信拒绝派发';
  return error || '原因未知';
}

function guardText() {
  const d = S.d;
  if (!d || !d.guard) return '—';
  if (guardPaused()) return `已暂停${String(d.guardReason || '').startsWith('user-stop') ? '（手动停止）' : ''} · 微信被冻结后不会自动解冻`;
  let text = `已开启${d.guardWatch ? ' · 微信被冻结后立即解冻' : ''}`;
  if (!d.guardRunning) text += ' · 看守进程未运行';
  if (d.guardRestarts > 0) text += ` · 1 小时内重启 ${d.guardRestarts} 次`;
  return text;
}

function appliedInfo() {
  const d = S.d;
  if (!d) return { text: '', tone: 'neutral' };
  if (!d.module) return { text: '安装模块并重启手机后才能保存设置。', tone: 'warn' };
  if (!S.conf) return { text: `配置文件无效：${S.confError || '配置无法读取'}。保存一次即可用上面的设置重写它。`, tone: 'error' };
  if (state() === 'config-pending' || portPending()) return { text: '已保存，重新启动微信后生效：服务仍在使用旧的端口或令牌。', tone: 'warn' };
  if (serving()) return { text: '设置已生效：微信里的服务正在使用这份配置。', tone: 'ok' };
  if (state() === 'wechat-frozen') return { text: '设置已生效：服务暂停期间仍沿用这份配置。', tone: 'ok' };
  return { text: '保存后，重新启动微信时生效。', tone: 'neutral' };
}

function diagnosticRows() {
  const d = S.d;
  const on = serving();
  const status = statusView();
  const p = published();
  const send = status?.send;
  const keep = status?.keepalive;
  const l = (on || (paused() && known())) ? login() : null;
  const row = (label, value, tone = 'neutral') => ({ label, value, tone });

  let switchText = '未知', switchTone = 'neutral';
  if (d) { switchText = d.enabled ? '开启' : '已关闭'; switchTone = d.enabled ? 'ok' : 'neutral'; }

  let moduleText = '未知', moduleTone = 'neutral';
  if (d) {
    moduleText = !d.module ? '未安装' : d.version || '已安装';
    if (d?.updateVersion) moduleText += `（${d.updateVersion} 待重启手机）`;
    moduleTone = !d.module ? 'error' : d.updateVersion ? 'warn' : 'ok';
  }

  let runningText = '未连接', runningTone = 'error';
  if (!d) { runningText = '未知'; runningTone = 'neutral'; }
  else if (!d.enabled) { runningText = '已停止（模块开关关闭）'; runningTone = 'neutral'; }
  else if (on) {
    runningText = `v${S.status.version || '?'}`;
    runningTone = d.version && d.version !== `v${S.status.version}` ? 'warn' : 'ok';
    if (d.version && d.version !== `v${S.status.version}`) runningText += '（与已安装的模块不同，重启手机后更新）';
  } else if (status || p) {
    runningText = `v${serviceVersion()}（暂停中，沿用暂停前状态）`;
    runningTone = 'warn';
  }

  let wechatText = '—', wechatTone = 'neutral';
  if (S.installed) {
    wechatText = `${S.wechatVersion || '已安装'}${S.wechatCode ? `（${S.wechatCode}）` : ''}`;
    wechatTone = S.wechatVersion ? 'ok' : 'warn';
  } else if (d) {
    wechatText = '未安装'; wechatTone = 'error';
  }

  const androidText = S.android ? `Android ${S.android}${S.androidSdk ? `（API ${S.androidSdk}）` : ''}` : '—';

  let methodsText = '—', methodsTone = 'neutral';
  if (on) {
    if (l) {
      const count = (l.features || []).length;
      methodsText = `${count} / ${S.status.standard_methods || 37} 个标准方法`;
      methodsTone = count > 0 ? 'ok' : 'warn';
    } else {
      methodsText = '等待登录';
    }
  }

  const k = on || (paused() && known());
  let capability = sendText(k), capabilityTone = 'neutral';
  const sendSt = k ? sendState() : '';
  if (sendSt === 'ready') capabilityTone = 'ok';
  else if (sendSt === 'waiting' || sendSt === 'unready') capabilityTone = 'warn';
  else if (sendSt === 'incompatible') capabilityTone = 'error';
  if (send?.detail && sendSt === 'incompatible') capability += `（${send.detail}）`;

  const counts = send
    ? `已发 ${send.sent || 0} · 失败 ${send.failed || 0} · 拒绝 ${send.rejected || 0} · 撤回 ${send.recalled || 0} · 媒体 ${send.media || 0}`
    : '—';
  const countsTone = send ? ((send.failed || 0) + (send.rejected || 0) > 0 ? 'warn' : 'ok') : 'neutral';

  let last = '—', lastTone = 'neutral';
  if (send && 'last_age_ms' in send) {
    const age = on ? ago(send.last_age_ms) : '暂停前';
    last = `${age} · ${send.last_ok ? '已交给微信派发' : '未发出：' + reason(send.last_error || '')}`;
    lastTone = send.last_ok ? 'ok' : 'warn';
  }

  let eventsText = '—', eventsTone = 'neutral';
  if (status?.events) {
    const ev = status.events;
    eventsText = `${ev.watching ? '监听中' : '未监听'} · 已投递 ${ev.emitted || 0} · 跳过 ${ev.skipped || 0} · 丢弃 ${ev.dropped || 0}`;
    eventsTone = ev.watching && !(ev.dropped > 0) ? 'ok' : 'warn';
  }

  const replayText = on && S.status.event_replay ? `开启 · 最多 ${S.status.replay_capacity} 条` : '—';
  const replayTone = replayText === '—' ? 'neutral' : 'ok';

  const ni = noticeInfo(status);
  const noticeText = status ? ni.value : '—';
  const noticeTone = status ? ni.tone : 'neutral';

  let wakeText = '—', wakeTone = 'neutral';
  if (keep) {
    if (keep.wakelock === false) wakeText = '已释放';
    else if (keep.cpu_held && keep.wifi_held) { wakeText = '自动持有（CPU · Wi-Fi）'; wakeTone = 'ok'; }
    else if (keep.cpu_held) { wakeText = '自动持有（仅 CPU）'; wakeTone = 'ok'; }
    else if (keep.wifi_held) { wakeText = '自动持有（仅 Wi-Fi）'; wakeTone = 'ok'; }
    else { wakeText = '已请求，尚未持有'; wakeTone = 'warn'; }
  }

  const guardStr = guardText();
  let guardTone = 'neutral';
  if (d?.guard) guardTone = guardPaused() ? 'neutral' : (d.guardRunning ? 'ok' : 'warn');

  let publishedText = '—', publishedTone = 'neutral';
  if (S.published) {
    if (p) {
      publishedText = p.changed_at ? `已发布 · ${ago(Math.max(0, S.now - p.changed_at))}更新` : '已发布';
      publishedTone = 'ok';
    } else if (d) {
      publishedText = '来自旧进程（尚未更新）';
      publishedTone = 'warn';
    }
  }

  let stealthText = '—', stealthTone = 'neutral';
  if (status?.stealth) {
    const stl = status.stealth;
    const findings = ['maps', 'threads', 'env', 'files'].reduce((n, key) => n + Number(stl[key]?.findings || 0), 0);
    if (stl.clean !== false && findings === 0) {
      const age = Math.max(0, Math.round(Number(stl.cache_age_ms || 0) / 1000));
      stealthText = `正常 · 0 项异常${stl.cache_age_ms != null ? ` · 缓存 ${age} 秒` : ''}`;
      stealthTone = 'ok';
    } else {
      stealthText = `发现 ${findings} 项异常`;
      stealthTone = 'warn';
    }
  }

  let zygiskText = '—', zygiskTone = 'neutral';
  if (on) { zygiskText = '已加载（服务运行中）'; zygiskTone = 'ok'; }
  else if (d && !d.so) { zygiskText = '模块原生库缺失'; zygiskTone = 'error'; }
  else if (d?.zygisk === 'loaded') { zygiskText = '已加载（Zygisk Next）'; zygiskTone = 'ok'; }
  else if (d?.zygisk === 'missing') { zygiskText = '未加载（Zygisk Next）'; zygiskTone = 'error'; }
  else if (d?.zygisk) { zygiskText = d.zygisk; }

  const applied = appliedInfo();

  return [
    row('模块开关', switchText, switchTone),
    row('已安装的模块', moduleText, moduleTone),
    row('运行中的服务', runningText, runningTone),
    row('微信版本', wechatText, wechatTone),
    row('系统版本', androidText, S.android ? 'ok' : 'neutral'),
    row('协议能力', methodsText, methodsTone),
    row('发送能力', capability, capabilityTone),
    row('发送计数', counts, countsTone),
    row('上次发送', last, lastTone),
    row('事件监听', eventsText, eventsTone),
    row('事件回放', replayText, replayTone),
    row('保活通知', noticeText, noticeTone),
    row('唤醒锁', wakeText, wakeTone),
    row('常驻守护', guardStr, guardTone),
    row('状态发布', publishedText, publishedTone),
    row('痕迹自检', stealthText, stealthTone),
    row('Zygisk 加载', zygiskText, zygiskTone),
    row('配置生效', applied.text || '—', applied.tone),
  ];
}

const DIAG_LABELS = ['模块开关', '已安装的模块', '运行中的服务', '微信版本', '系统版本', '协议能力', '发送能力',
  '发送计数', '上次发送', '事件监听', '事件回放', '保活通知', '唤醒锁', '常驻守护', '状态发布', '痕迹自检',
  'Zygisk 加载', '配置生效'];

function report() {
  const info = heroLine();
  const lines = ['知言 · 诊断报告', `检查时间：${new Date().toLocaleString('zh-CN', { hour12: false })}`, `结论：${info.title}`];
  diagnosticRows().forEach((row) => lines.push(`${row.label}：${row.value}`));
  if (S.conf) lines.push(`配置：端口 ${S.conf.port}`);
  else if (S.confError) lines.push(`配置：无效（${S.confError}）`);
  lines.push('报告只含版本、状态与错误计数，不含令牌、微信号、昵称或消息内容。');
  return lines.join('\n');
}

// ---------------------------------------------------------------- 页面

const refreshBtn = iconButton('refresh', '刷新状态', () => refresh());
const pillText = h('span', { class: 'txt', text: '检查中' });
const statusPill = h('button', { class: 'status-pill neutral', type: 'button', 'aria-live': 'polite',
  'aria-label': '查看诊断', title: '查看诊断', onclick: () => jumpTo('diagnostics') }, h('span', { class: 'dot' }), pillText);

function jumpTo(id) {
  const target = document.getElementById(id);
  if (!target) return;
  target.focus({ preventScroll: true });
  target.scrollIntoView({ block: 'start', behavior: matchMedia('(prefers-reduced-motion: reduce)').matches ? 'auto' : 'smooth' });
}

const heroCard = makeHero('知言服务', {
  stats: [{ label: '客户端' }, { label: '已在线' }, { label: '监听端口' }, { label: '当前账号' }],
});
const chain = stepper(['微信', '知言服务', '微信账号', '消息发送']);

const endpoint = item({ icon: 'open', title: `http://127.0.0.1:${DEFAULT_PORT}`, sub: 'Satori 地址 · 只供本机客户端使用',
  trailing: iconButton('copy', '复制连接地址', () => copy(`http://127.0.0.1:${port()}`, '连接地址')) });
const tokenRow = item({ icon: 'key', title: '令牌', sub: '读取中',
  trailing: iconButton('copy', '复制令牌', () => (S.conf ? copy(S.conf.token, '令牌') : snack('读不到令牌：需要有效的配置'))) });
const copyYamlBtn = button('复制 Koishi 接入配置', 'tonal', copyYaml, 'copy');

const noticeTitle = h('b', { text: '常驻通知未显示' });
const noticeBody = h('p');
const noticeAlert = h('section', { class: 'alert-card', hidden: true, 'aria-live': 'polite' },
  h('span', { class: 'alert-glyph' }, icon('warning')),
  h('div', { class: 'alert-text' }, noticeTitle, noticeBody),
  button('通知设置', 'tonal', notifySettings, 'settings'));

const portField = h('input', { inputmode: 'numeric', autocomplete: 'off', placeholder: String(DEFAULT_PORT), enterkeyhint: 'done' });
const tokenField = h('input', { type: 'password', autocomplete: 'off', spellcheck: 'false', autocapitalize: 'off', class: 'mono', enterkeyhint: 'done' });
const portHint = h('span', { class: 'hint', text: '1024–65535。改了端口，客户端里的地址也要一起改。' });
const tokenHint = h('span', { class: 'hint', text: '32–128 位英文字母、数字、- 或 _。客户端必须填写相同的令牌。' });
const eye = iconButton('eye', '显示令牌', () => {
  const show = tokenField.type === 'password';
  tokenField.type = show ? 'text' : 'password';
  eye.replaceChildren(icon(show ? 'eyeOff' : 'eye'));
  eye.setAttribute('aria-label', show ? '隐藏令牌' : '显示令牌');
  eye.title = show ? '隐藏令牌' : '显示令牌';
});
const saveBtn = button('保存', 'filled', save, 'check');
const appliedText = h('p', { class: 'applied neutral', role: 'status' });
/** 表单最近一次从文件载入的值；与它不同即为草稿，草稿期间轮询不覆盖输入。 */
let formBase = { port: '', token: '' };

const moduleSwitch = switchItem({ icon: 'power', title: '模块开关', onChange: setEnabled });
const guardSwitch = switchItem({ icon: 'shield', title: '保活看守', onChange: setGuard });
const openRow = item({ icon: 'open', title: '打开微信', sub: '服务随微信主进程运行', onClick: openWeChat });
const restartRow = item({ icon: 'restart', title: '重新启动微信', sub: '让新设置生效；客户端会短暂断开', onClick: restartWeChat });
const bgRow = item({ icon: 'settings', title: '后台运行设置', sub: '打开微信的应用详情，允许后台运行，减少被系统冻结', onClick: wechatSettings });
const notifyRow = item({ icon: 'pending', title: '通知设置', sub: '微信通知权限与「知言服务状态」渠道', onClick: notifySettings });
const killRow = item({ icon: 'power', title: '停止保活并关闭微信', sub: '之后不会自动拉起，直到重新开启看守', onClick: stopWeChat, danger: true });
const diag = dataList(DIAG_LABELS);
let up;
const bannerStack = h('div', { class: 'banner-stack', hidden: true });
up = updates('知言', () => refresh(), () => {
  bannerStack.hidden = up.cards.every((card) => card.hidden);
});
bannerStack.append(...up.cards);

function fieldBox(label, input, trailing) {
  return h('label', { class: 'field' }, input, h('span', { text: label }), trailing);
}

document.body.append(
  topBar('知言', '微信 · Satori v1', statusPill, [
    barButton('连接设置', 'settings', () => jumpTo('connection')),
    barButton('检查更新', 'update', () => jumpTo('updates')),
    refreshBtn,
  ]),
  h('main', {},
    bannerStack,
    heroCard.el,
    noticeAlert,
    section('连接链路'), chain.el,
    h('div', { class: 'columns' },
      h('div', { class: 'col' },
        section('客户端接入'), group(endpoint, tokenRow), h('div', { class: 'row compact' }, copyYamlBtn),
        note('Satori 客户端填这个地址即可（接口 /v1/…，事件 /v1/events）；令牌作为 Bearer 鉴权。'),
        section('连接设置', 'connection'),
        h('div', { class: 'form card-surface' },
          h('div', { class: 'field-row' },
            h('div', { class: 'field-wrap' },
              fieldBox('本机端口', portField), portHint),
            h('div', { class: 'field-wrap' },
              fieldBox('令牌', tokenField, eye), tokenHint)),
          appliedText,
          h('div', { class: 'row' }, saveBtn,
            button('生成新令牌', 'tonal', generateToken, 'key'),
            button('重新启动微信', 'text', restartWeChat, 'restart'))),
        note('常驻通知与唤醒锁由服务自动管理：模块开启时自动发布状态通知、自动持有 CPU 与 Wi-Fi 锁；关闭模块时一起撤销，不需要在通知里点按。')),
      h('div', { class: 'col' },
        section('模块'), group(moduleSwitch),
        section('微信'), group(openRow, restartRow, guardSwitch, bgRow, notifyRow, killRow),
        note('保活看守在 root 侧运行：微信被系统冻结时立刻解冻，微信退出了就拉起。KernelSU 模块列表里知言的操作按钮同样切换它。'),
        section('更新', 'updates'), up.list,
        note('优先使用阿里云，失败时切换到 GitHub。安装前核对 SHA-256，重启手机后生效。'))),
    section('诊断', 'diagnostics'), diag.el,
    h('div', { class: 'row' }, button('复制报告', 'tonal', () => copy(report(), '诊断报告'), 'copy')),
    note('报告只含版本、状态与错误计数，不含令牌、微信号、昵称或消息内容。'),
    h('p', { class: 'note footer', text: '关闭这个页面不影响服务：服务在微信里运行。' }),
  ),
);

portField.addEventListener('input', validate);
tokenField.addEventListener('input', validate);
for (const field of [portField, tokenField]) {
  field.addEventListener('keydown', (e) => {
    if (e.key === 'Enter') {
      e.preventDefault();
      if (!saveBtn.disabled) save();
    }
  });
}

function dirty() {
  return portField.value.trim() !== formBase.port || tokenField.value !== formBase.token;
}

function validate() {
  const p = portField.value.trim();
  const portOk = /^\d+$/.test(p) && +p >= 1024 && +p <= 65535;
  const tokenOk = TOKEN_RE.test(tokenField.value);
  portField.parentElement.classList.toggle('invalid', !!p && !portOk);
  tokenField.parentElement.classList.toggle('invalid', !!tokenField.value && !tokenOk);
  portHint.className = `hint${p && !portOk ? ' error' : ''}`;
  tokenHint.className = `hint${tokenField.value && !tokenOk ? ' error' : ''}`;
  setText(tokenHint, tokenField.value && !tokenOk
    ? (tokenField.value.length < 32 ? `令牌太短：至少 32 位，现在 ${tokenField.value.length} 位` : '令牌只能用英文字母、数字、- 或 _')
    : '32–128 位英文字母、数字、- 或 _。客户端必须填写相同的令牌。');
  saveBtn.disabled = !(portOk && tokenOk) || !S.d?.module || (!!S.conf && !dirty());
  return portOk && tokenOk;
}

async function save() {
  if (!validate()) return;
  saveBtn.disabled = true;
  const text = `# 由知言管理页写入；未知键或非法值会让服务端拒绝启动。\nport=${+portField.value.trim()}\ntoken=${tokenField.value}\n`;
  const r = await ctl('write-conf', toB64(text));
  if (r.kv.ok === '1') {
    S.conf = { port: +portField.value.trim(), token: tokenField.value };
    portField.value = String(S.conf.port);
    formBase = { port: portField.value, token: tokenField.value };
    snack('已保存。重新启动微信后生效', { label: '重启微信', run: restartWeChat });
  } else {
    snack(r.kv.error || '保存失败');
  }
  refresh();
}

function generateToken() {
  tokenField.value = newToken();
  validate();
  snack('已生成新令牌。保存并重启微信后，客户端也要换成它。');
}

function setPill(tone, text) {
  statusPill.className = `status-pill ${tone}`;
  setText(pillText, text);
}

function render() {
  const info = heroLine();
  heroCard.set(info);
  setPill(info.tone, info.title);

  const on = serving();
  const status = statusView();
  const p = published();
  const keep = status?.keepalive;
  const l = (on || (paused() && known())) ? login() : null;
  heroCard.setStat(0, status ? String(keep?.clients ?? p?.clients ?? 0) : '—');
  heroCard.setStat(1, on && keep ? duration(keep.uptime_ms || 0) : paused() && known() ? '已暂停' : '—');
  heroCard.setStat(2, String(p?.port || port()));
  heroCard.setStat(3, l ? (displayName(l) || l.user.id) : '—');

  const tones = steps(), values = stepValues();
  const titles = ['微信', '知言服务', '微信账号', '消息发送'];
  chain.set(titles.map((title, i) => ({ title, tone: STEP_TONE[tones[i]] || 'info', sub: values[i] })));

  endpoint.title(`http://127.0.0.1:${port()}`);
  tokenRow.sub(S.conf ? `已设置 · ${S.conf.token.length} 位` : S.d ? '不可用' : '读取中');

  const dd = S.d;
  const ni = noticeInfo(status);
  const showNotice = on && !!dd?.enabled && !dd.disabled && !dd.removing && !!ni.issue;
  noticeAlert.hidden = !showNotice;
  if (showNotice) setText(noticeBody, noticeAlertText(ni.issue));

  bannerStack.hidden = up.cards.every((card) => card.hidden);

  const focused = [portField, tokenField].includes(document.activeElement);
  if (!dirty() && !focused && S.d) {
    const c = S.conf || {};
    portField.value = String(c.port ?? DEFAULT_PORT);
    tokenField.value = c.token || '';
    formBase = { port: portField.value, token: tokenField.value };
  }
  validate();
  const applied = appliedInfo();
  setText(appliedText, applied.text);
  appliedText.className = `applied ${applied.tone}`;

  const off = !dd || !dd.module;
  moduleSwitch.checked(dd?.enabled ?? true).disabled(off)
    .sub(!dd ? '读取中' : dd.enabled ? '开启：服务、通知与保活都在运行' : '已关闭：端口、通知与保活都已停下');
  const guardOn = !!dd?.guard && !guardPaused();
  guardSwitch.checked(guardOn).disabled(off || !dd?.guard || !dd.enabled)
    .sub(!dd?.guard ? '没有找到保活看守' : guardText());
  openRow.disabled(!S.installed);
  restartRow.disabled(!S.installed || !dd?.enabled || S.restarting);
  bgRow.disabled(!S.installed);
  notifyRow.disabled(!S.installed);
  killRow.disabled(!S.installed || !dd?.guard);

  const rows = diagnosticRows();
  diag.set(rows.map((row) => row.value), rows.map((row) => row.tone));
}

async function probe() {
  refreshBtn.classList.add('spin');
  const r = await ctl('probe');
  const p = readProbe(r);
  refreshBtn.classList.remove('spin');
  up.sync(p);
  render();
}

const refresh = poll(probe, 4000);
render();
refresh();
