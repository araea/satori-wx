// 知言特有的状态判定、诊断与配置格式。公共交互见 ui.js。
(function () {
'use strict';
var UI = window.Satori;
var ctl = UI.ctl, fromB64 = UI.fromB64, toB64 = UI.toB64, parseJson = UI.parseJson, snack = UI.snack,
  confirmDialog = UI.confirmDialog, copy = UI.copy, duration = UI.duration, ago = UI.ago, dashboard = UI.dashboard;

const DEFAULT_PORT = 5601;
const PAUSE_GRACE_MS = 30000;
const OLD_MODULE_PROBE_MS = 16 * 60000;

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
  return { port: port || DEFAULT_PORT, token };
}

// ---------------------------------------------------------------- 一次检查

/** 由 ctl.sh probe 的输出得到的快照，外加跨次检查才知道的事（连续失败的起点、同一进程里最近一次应答）。 */
const S = { checked: false, restarting: false, bridge: true, d: null, conf: null, confError: '', status: null, meta: null,
  http: 0, failure: '', failSince: 0, carried: null, published: null, wechatVersion: '', wechatCode: '',
  android: '', androidSdk: '', installed: false, now: 0 };

function readProbe(r) {
  const p = r.ok ? r.kv : {};
  S.checked = true;
  S.bridge = r.bridge;
  if (!r.bridge || (p.module === undefined && p.version === undefined)) {
    S.d = null; S.conf = null; S.confError = ''; S.status = null; S.meta = null;
    S.http = 0; S.failure = ''; S.failSince = 0; S.carried = null; S.published = null;
    S.installed = false; S.wechatVersion = ''; S.wechatCode = ''; S.android = ''; S.androidSdk = '';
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
  S.status = S.http === 200 ? parseJson(p.status) : null;
  S.meta = S.http === 200 ? parseJson(p.meta) : null;
  S.published = parseJson(p.published);
  S.now = (Number(p.now) || 0) * 1000 || Date.now();
  if (S.status) {
    S.failSince = 0;
    S.carried = { pid: S.d.pid, status: S.status };
  } else if (!S.failSince) {
    S.failSince = S.now;
  }
  return p;
}

const serving = () => S.http === 200 && !!S.status;
const guardPaused = () => (S.d && S.d.guard) === 'PAUSED';
const port = () => S.conf ? S.conf.port : DEFAULT_PORT;

/** 模块发布的状态，仅当它属于眼下这个微信进程（pid 对得上）。 */
function published() {
  const p = S.published;
  return p && S.d && S.d.pid > 0 && p.pid === S.d.pid ? p : null;
}

function carried() {
  return !serving() && S.carried && S.d && S.d.pid > 0 && S.carried.pid === S.d.pid;
}

const statusView = () => (serving() ? S.status : carried() ? S.carried.status : null);
const known = () => !!statusView() || !!published();

function paused() {
  if (S.d && S.d.frozen) return true;
  return S.failure === 'timeout' && known() && (S.failSince <= 0 || S.now - S.failSince < PAUSE_GRACE_MS);
}

function sendState() {
  const status = S.status;
  const send = status && status.send;
  if (send) {
    if (send.state) return send.state;
    if (send.dispatcher) return 'ready';
    if (send.resolved) return 'waiting';
    return ((status.keepalive && status.keepalive.uptime_ms) || 0) > OLD_MODULE_PROBE_MS ? 'incompatible' : 'unready';
  }
  return '';
}

function login() {
  const meta = S.meta;
  const logins = meta && Array.isArray(meta.logins) ? meta.logins : [];
  for (const l of logins) if (l && l.status === 1 && l.user) return l;
  return null;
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
    if (!S.meta || !Array.isArray(S.meta.logins)) return 'meta-unavailable';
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
  ui.refresh();
  return r;
}

const openWeChat = () => act(['open'], '没能打开微信');
const wechatSettings = () => act(['app-settings'], '没能打开应用详情');
const notifySettings = () => act(['notify-settings'], '没能打开通知设置');

async function restartWeChat() {
  if (S.restarting) return;
  S.restarting = true;
  ui.render();
  const r = await ctl('restart');
  if (!r.ok || r.kv.error) snack(r.kv.error || '重启微信失败');
  setTimeout(() => { S.restarting = false; ui.refresh(); }, 3000);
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

const copyDiagAction = { label: '复制诊断', icon: 'copy', kind: 'tonal', run: () => copy(report(), '诊断报告') };
// ---------------------------------------------------------------- 结论

function noticeInfo(hz) {
  const keep = hz && hz.keepalive;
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
    fix: { label: '前往设置', icon: 'settings', kind: 'filled', run: () => { location.hash = 'connection'; } },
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
    case 'config-bad': return { tone: 'error', title: '配置文件无效', detail: `${S.confError || '配置无法读取'}。服务端不会启动；在连接设置里重新保存一次即可修复。`, actions: [A.fix] };
    case 'module-broken': return { tone: 'error', title: '模块文件缺失', detail: '模块目录里的 zygisk/arm64-v8a.so 不见了或无法读取。重新刷入完整的 satori-wx-server 模块包，然后重启手机。', actions: [copyDiagAction] };
    case 'no-wechat': return { tone: 'error', title: '没有安装微信', detail: '知言运行在微信里，请先安装微信。' };
    case 'wechat-stopped': return { tone: 'warning', title: '微信没有在运行', detail: '知言服务随微信启动。系统在后台回收了微信时，服务也会一起停下。打开微信后服务随之恢复。', actions: [A.open] };
    case 'not-injected': return {
      tone: 'error', title: '模块未被加载',
      detail: '微信在运行，但 Zygisk Next 的已加载列表里没有知言。请确认 Zygisk Next 已安装并启用、模块作用域包含微信、知言模块处于启用状态，然后重启手机后再试。',
      actions: [A.restart, copyDiagAction],
    };
    case 'wechat-frozen': {
      const title = d.frozen ? '微信已冻结' : '服务暂时没有回应';
      const detail = d.frozen ? '系统暂停了后台微信。打开微信即可恢复连接。' : '微信仍在运行，服务暂时无响应。稍后会自动重试。';
      return guardPaused()
        ? { tone: 'warning', title, detail: detail + '保活看守已暂停。', actions: [A.open, A.guard] }
        : { tone: 'warning', title, detail, actions: [A.open, A.settings] };
    }
    case 'service-down': return { tone: 'error', title: '服务没有响应',
      detail: d.updatePending ? '模块更新已经刷入但还没生效。重启手机后再试。'
        : `微信在运行，但端口 ${port()}${S.failure === 'refused' ? ' 拒绝连接（服务没有启动）。' : ' 没有回应。'}刚刷入模块时需要重启手机；若重启微信仍未恢复，请检查 Zygisk Next 是否已启用应用模块。`,
      actions: [A.restart, copyDiagAction] };
    case 'config-pending': return { tone: 'warning', title: '新设置尚未生效', detail: '服务仍在使用旧的端口或令牌。重新启动微信后生效；客户端也要换成新的设置。', actions: [A.restart] };
    case 'meta-unavailable': return { tone: 'warning', title: '账号状态未知', detail: '服务已响应，暂时无法读取登录信息。稍后刷新重试。', actions: [copyDiagAction] };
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
      const account = login();
      const name = displayName(account) || account.user.id;
      return { tone: 'success', title: '服务就绪', detail: name ? `已登录 · ${name}` : '微信已登录' };
    }
  }
}

function serviceVersion() {
  return (statusView() || {}).version || (published() || {}).version || '?';
}

const STEP_TONE = { ok: 'ok', wait: 'wait', fail: 'fail', unknown: 'info' };

function steps() {
  const st = state();
  if (['switched-off', 'module-off', 'checking', 'restarting', 'no-root', 'probe-failed', 'config-bad'].includes(st)) {
    return ['unknown', 'unknown', 'unknown', 'unknown'];
  }
  const d = S.d, on = serving(), isPaused = st === 'wechat-frozen';
  const wechat = !S.installed ? 'fail' : on ? 'ok' : d.frozen || isPaused ? 'wait' : d.pid > 0 ? 'ok' : 'wait';
  const service = on ? 'ok' : st === 'config-pending' ? 'wait' : isPaused ? 'wait'
    : ['wechat-stopped', 'no-wechat'].includes(st) ? 'unknown' : 'fail';
  const l = on && login();
  const account = !on || st === 'meta-unavailable' ? 'unknown' : l ? 'ok' : d.authed ? 'fail' : 'wait';
  const send = { ready: 'ok', waiting: 'wait', unready: 'wait', incompatible: 'fail' }[on ? sendState() : ''] || 'unknown';

  return [wechat, service, account, send];
}

function stepValues() {
  const st = state();
  const d = S.d;
  if (st === 'checking' || st === 'restarting') return Array(4).fill('检查中');
  if (!d) return Array(4).fill('未知');
  if (st === 'switched-off' || st === 'module-off') return ['—', '已关闭', '—', '—'];
  const on = serving(), suspended = st === 'wechat-frozen';
  const app = suspended ? '已暂停' : !S.installed ? '未安装' : d.pid ? '运行中' : '未启动';
  const service = on ? '已连接' : suspended ? '已暂停' : st === 'config-pending' ? '待重启'
    : st === 'config-bad' ? '配置无效' : '未连接';
  const account = !on ? '—' : login() ? '已登录' : st === 'meta-unavailable' ? '未知' : d.authed ? '未识别' : '待登录';
  const send = { ready: '可用', waiting: '等待网络', unready: '未就绪', incompatible: '不兼容' };
  return [app, service, account, on ? send[sendState()] || '未知' : '—'];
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
  let text = `已开启${d.guardWatch ? ' · 冻结后自动解冻' : ''}`;
  if (!d.guardRunning) text += ' · 看守进程未运行';
  if (d.guardRestarts > 0) text += ` · 1 小时内重启 ${d.guardRestarts} 次`;
  return text;
}

function appliedInfo() {
  const d = S.d;
  if (!d) return { text: '无法读取模块设置。', tone: 'neutral' };
  if (!d.module) return { text: '安装模块并重启手机后才能保存设置。', tone: 'warn' };
  if (!S.conf) return { text: `${S.confError || '配置无法读取'}。保存可重建配置。`, tone: 'error' };
  if (state() === 'config-pending' || portPending()) return { text: '微信仍在使用旧配置，重启微信后生效。', tone: 'warn' };
  if (serving()) return { text: '已生效，微信正在使用这份配置。', tone: 'ok' };
  if (state() === 'wechat-frozen') return { text: '服务已暂停，恢复后可确认设置是否生效。', tone: 'neutral' };
  return { text: '保存后，重新启动微信时生效。', tone: 'neutral' };
}

function diagnosticRows(shared = false) {
  const d = S.d;
  const on = serving();
  const status = on ? S.status : null;
  const p = published();
  const send = status && status.send;
  const keep = status && status.keepalive;
  const l = on && login();
  const row = (group, label, value, tone = 'neutral') => ({ group, label, value, tone });

  let switchText = '未知', switchTone = 'neutral';
  if (d) { switchText = d.enabled ? '开启' : '已关闭'; switchTone = d.enabled ? 'ok' : 'neutral'; }

  let moduleText = '未知', moduleTone = 'neutral';
  if (d) {
    moduleText = !d.module ? '未安装' : d.version || '已安装';
    if (d.updateVersion) moduleText += `（${d.updateVersion} 待重启手机）`;
    moduleTone = !d.module ? 'error' : d.updateVersion ? 'warn' : 'ok';
  }

  let runningText = '未连接', runningTone = 'error';
  if (!d) { runningText = '未知'; runningTone = 'neutral'; }
  else if (!d.enabled) { runningText = '已停止（模块开关关闭）'; runningTone = 'neutral'; }
  else if (on) {
    runningText = `v${S.status.version || '?'}`;
    runningTone = d.version && d.version !== `v${S.status.version}` ? 'warn' : 'ok';
    if (d.version && d.version !== `v${S.status.version}`) runningText += '（与已安装的模块不同，重启手机后更新）';
  } else if (paused() && known()) {
    runningText = `v${serviceVersion()}（暂停中，沿用暂停前状态）`;
    runningTone = 'warn';
  }

  let wechatText = '—', wechatTone = 'neutral';
  if (d && S.installed) {
    wechatText = `${S.wechatVersion || '已安装'}${S.wechatCode ? `（${S.wechatCode}）` : ''}`;
    wechatTone = S.wechatVersion ? 'ok' : 'warn';
  } else if (d) {
    wechatText = '未安装'; wechatTone = 'error';
  }

  const androidText = S.android ? `Android ${S.android}${S.androidSdk ? `（API ${S.androidSdk}）` : ''}` : '—';

  let methodsText = '—', methodsTone = 'neutral';
  if (on) {
    if (state() === 'meta-unavailable') { methodsText = '账号状态未知'; methodsTone = 'warn'; }
    else if (l) {
      const count = (l.features || []).length;
      methodsText = `${count} / ${S.status.standard_methods || 37} 个标准方法`;
      methodsTone = count > 0 ? 'ok' : 'warn';
    } else {
      methodsText = '等待登录';
    }
  }

  let capability = sendText(on), capabilityTone = 'neutral';
  const sendSt = on ? sendState() : '';
  if (sendSt === 'ready') capabilityTone = 'ok';
  else if (sendSt === 'waiting' || sendSt === 'unready') capabilityTone = 'warn';
  else if (sendSt === 'incompatible') capabilityTone = 'error';
  if (!shared && send && send.detail && sendSt === 'incompatible') capability += `（${send.detail}）`;

  const counts = send
    ? `已发 ${send.sent || 0} · 失败 ${send.failed || 0} · 拒绝 ${send.rejected || 0} · 撤回 ${send.recalled || 0} · 媒体 ${send.media || 0}`
    : '—';
  const countsTone = send ? ((send.failed || 0) + (send.rejected || 0) > 0 ? 'warn' : 'ok') : 'neutral';

  let last = '—', lastTone = 'neutral';
  if (send && 'last_age_ms' in send) {
    const age = ago(send.last_age_ms);
    last = `${age} · ${send.last_ok ? '已交给微信派发' : '未发出：' + (shared ? '失败' : reason(send.last_error || ''))}`;
    lastTone = send.last_ok ? 'ok' : 'warn';
  }

  let eventsText = '—', eventsTone = 'neutral';
  if (status && status.events) {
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
  if (d && d.guard) guardTone = guardPaused() ? 'neutral' : (d.guardRunning ? 'ok' : 'warn');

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
  if (status && status.stealth) {
    const stl = status.stealth;
    const findings = ['maps', 'threads', 'env', 'files'].reduce((n, key) => n + Number((stl[key] || {}).findings || 0), 0);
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
  else if ((d && d.zygisk) === 'loaded') { zygiskText = '已加载（Zygisk Next）'; zygiskTone = 'ok'; }
  else if ((d && d.zygisk) === 'missing') { zygiskText = '未加载（Zygisk Next）'; zygiskTone = 'error'; }
  else if (d && d.zygisk) { zygiskText = d.zygisk; }

  const applied = appliedInfo();
  if (shared && S.confError) applied.text = '配置无效';

  const RUN = '运行状态', LINK = '连接与协议', DEV = '设备与资源';
  return [
    row(RUN, '模块开关', switchText, switchTone),
    row(RUN, '已安装的模块', moduleText, moduleTone),
    row(RUN, '运行中的服务', runningText, runningTone),
    row(RUN, '配置生效', applied.text || '—', applied.tone),
    row(RUN, '常驻守护', guardStr, guardTone),
    row(RUN, '状态发布', publishedText, publishedTone),
    row(LINK, '微信版本', wechatText, wechatTone),
    row(LINK, '协议能力', methodsText, methodsTone),
    row(LINK, '发送能力', capability, capabilityTone),
    row(LINK, '发送计数', counts, countsTone),
    row(LINK, '上次发送', last, lastTone),
    row(LINK, '事件监听', eventsText, eventsTone),
    row(LINK, '事件回放', replayText, replayTone),
    row(DEV, '系统版本', androidText, S.android ? 'ok' : 'neutral'),
    row(DEV, '保活通知', noticeText, noticeTone),
    row(DEV, '唤醒锁', wakeText, wakeTone),
    row(DEV, '痕迹自检', stealthText, stealthTone),
    row(DEV, 'Zygisk 加载', zygiskText, zygiskTone),
  ];
}

function report() {
  const info = heroLine();
  const lines = ['知言 · 诊断报告', `检查时间：${new Date().toLocaleString('zh-CN', { hour12: false })}`, `结论：${info.title}`];
  diagnosticRows(true).forEach((row) => lines.push(`${row.label}：${row.value}`));
  if (S.conf) lines.push(`配置：端口 ${S.conf.port}`);
  else if (S.confError) lines.push('配置：无效');
  lines.push('报告只含版本、状态与错误计数，不含令牌、微信号、昵称或消息内容。');
  return lines.join('\n');
}

function view() {
  const d = S.d || {};
  const on = serving() && d.enabled && !d.disabled && !d.removing && !S.restarting;
  const keep = (S.status && S.status.keepalive) || {};
  const ni = noticeInfo(S.status);
  const tones = steps();
  return {
    info: heroLine(), version: d.version, installed: S.installed, module: d.module,
    running: d.enabled, restarting: S.restarting, pending: state() === 'config-pending' || portPending(),
    stats: [on && keep.clients != null ? keep.clients : '—', on && keep.uptime_ms != null ? duration(keep.uptime_ms) : '—',
      on ? port() : '—'],
    steps: stepValues().map((sub, i) => ({ sub, tone: STEP_TONE[tones[i]] })),
    notice: on && d.enabled && !d.disabled && !d.removing && ni.issue ? noticeAlertText(ni.issue) : '',
    config: {
      port: port(), token: S.conf ? S.conf.token : '', writable: !!d.module, repair: !!S.confError,
      copyable: !!S.conf, applied: appliedInfo(),
    },
    guard: { available: !!d.guard, on: !!d.guard && !guardPaused(), text: d.guard ? guardText() : '看守不可用' },
    rows: diagnosticRows(),
  };
}

const ui = dashboard({
  name: '知言', host: '微信', labels: ['微信', '知言服务', '账号', '消息发送'],
  defaultPort: DEFAULT_PORT, tokenHelp: '32–128 位英文字母、数字、- 或 _',
  tokenError(token) {
    if (!token) return '请填写或生成令牌';
    if (token.length < 32 || token.length > 128) return `需要 32–128 位，当前 ${token.length} 位`;
    return TOKEN_RE.test(token) ? '' : '只能使用英文字母、数字、- 或 _';
  },
  async persist(draft) {
    const text = `port=${draft.port}\ntoken=${draft.token}\n`;
    const result = await ctl('write-conf', toB64(text));
    if (result.ok && result.kv.ok === '1') { S.conf = draft; S.confError = ''; }
    return result;
  },
  open: openWeChat, notify: notifySettings, background: wechatSettings, stop: stopWeChat, restart: restartWeChat,
  enable: setEnabled, guard: setGuard, probe: () => ctl('probe'), read: readProbe, view, report,
  ready: () => state() === 'ready' && !portPending(),
});
})();
