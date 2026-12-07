// 联控网页逻辑回归测试
// 1) 卡片独立性：联控面板必须是独立 section，不在「灯带设置」里，也没有保存按钮（改自动保存）
// 2) 自动保存 + 分开关 + 只剩 6 类勾选（灯珠数、外设开关不再同步），删除那行说明文字
// 3) 原 bug：用户拨总开关后，轮询不能把 linkCfg.enabled 冲回旧值
// 4) 自动保存参数：改完自动提交，状态行"正在保存… → 联控配置已保存"，分开关默认关 → linkon0=0
// 5) 分开关打开 → linkon0=1
// 6) IP 格式不对不提交，改对后重试
// 7) 保存后的保护窗 + 状态标签
// 8) collectLinkTarget 只收 6 类 + 分开关取值
// 9) 关闭状态回填
const fs = require('fs');
const path = require('path');
const vm = require('vm');
const assert = require('assert');

// 顶部有 await，整段包进 async main：CommonJS 文件里顶层 await 会被
// Node 判成"模块格式不确定"（require 和 top-level await 不能共存）
(async function main() {

const ino = fs.readFileSync(path.join(__dirname, '..', 'LAND_LED', 'LAND_LED.ino'), 'utf8');
const html = ino.match(/const char index_html\[\] PROGMEM = R"rawliteral\(([\s\S]*?)\n\)rawliteral";/)[1];

// ---------- 卡片独立性 / 面板结构 ----------
assert.ok(/<section class="p accordion-panel" id="linkCard">/.test(html), '联控应为独立卡片 id=linkCard');
const ledSetIdx = html.indexOf('id="ledCount"');
const linkCardIdx = html.indexOf('id="linkCard"');
assert.ok(ledSetIdx > 0 && linkCardIdx > ledSetIdx, '联控卡片应在灯带设置之后');
const ledSectionStart = html.lastIndexOf('<section', ledSetIdx);
const ledSectionEnd = html.indexOf('</section>', ledSetIdx);
const ledSection = html.slice(ledSectionStart, ledSectionEnd);
assert.ok(!ledSection.includes('linkEnable'), '灯带设置里不应再有联控控件');
assert.ok(ledSection.includes('restartDevice'), '灯带设置里应保留重启按钮');
assert.ok(html.includes('id="linkTag"'), '联控卡片应有状态标签');
const gridIdx = html.indexOf('<div class="grid">');
assert.ok(linkCardIdx > gridIdx, '联控卡片应在 .grid 内');
console.log('1) 联控独立卡片 OK');

// ---------- 自动保存：不能有保存按钮，状态行要按要求提示 ----------
assert.ok(!html.includes('id="saveLinkConfig"'), '保存按钮应已删除（改成自动保存）');
assert.ok(!html.includes('保存联控配置'), '不应再有"保存联控配置"按钮文案');
assert.ok(html.includes('正在保存'), '修改时状态行应显示"正在保存"');
assert.ok(html.includes('联控配置已保存'), '保存成功后状态行应显示"联控配置已保存"');
assert.ok(html.includes('id="linkTargetOn"'), '总开关下面应有分开关 linkTargetOn');
assert.ok(html.indexOf('id="linkTargetOn"') > html.indexOf('id="linkEnable"'),
          '分开关应排在总开关下面');
assert.ok(html.includes('id="linkTargetHint"'), '分开关应带"当前目标"提示');
// 只剩 6 个转发类型勾选框
const typeIds = html.match(/id="linkType[A-Za-z]+"/g) || [];
assert.strictEqual(typeIds.length, 6, '转发类型应只剩 6 个勾选框，实际: ' + typeIds.join(','));
assert.ok(!html.includes('linkTypeLed'), '灯珠数不再参与同步，勾选框应删除');
assert.ok(!html.includes('linkTypePeriph'), '外设开关不再参与同步，勾选框应删除');
console.log('2) 自动保存 + 分开关 + 6 类勾选 OK');

// ---------- JS 片段 ----------
const blocks = html.match(/<script>([\s\S]*?)<\/script>/g);
// 主脚本块的位置会随排版调整而变（皮肤/瀑布流已挪到它前面），按内容认块
const mainIdx = blocks.findIndex(b => b.indexOf('var LINK_TRIG_HTTP=1') > -1);
assert.ok(mainIdx > -1, '找不到主脚本块');
const script = blocks[mainIdx].replace(/^<script>/, '').replace(/<\/script>$/, '');
const start = script.indexOf('var LINK_TRIG_HTTP=1');
const end = script.indexOf('function fetchCurrentState(){');
assert.ok(start > 0 && end > start, '找不到联控 JS 片段');
const frag = script.slice(start, end);

// 自动保存那段在 DOMContentLoaded 里，单独切出来跑
const asStart = script.indexOf('var linkSaveTimer=null;');
const asEnd = script.indexOf('/* 二选一：转发时机 */');
assert.ok(asStart > 0 && asEnd > asStart, '找不到自动保存 JS 片段');
const fragAuto = script.slice(asStart, asEnd);

// ---------- 极简 DOM ----------
const els = {};
function mkEl(id) {
  const e = {
    id, value: '', textContent: '', checked: false, className: '', _cls: new Set(),
    style: {},
    classList: {
      contains: c => e._cls.has(c),
      add: c => e._cls.add(c),
      remove: c => e._cls.delete(c),
      toggle: (c, on) => { if (on === undefined) on = !e._cls.has(c); on ? e._cls.add(c) : e._cls.delete(c); return on; },
    },
    addEventListener() {},
  };
  els[id] = e;
  return e;
}
['linkIp', 'linkIndexText', 'linkEnable', 'linkTargetOn', 'linkTargetHint', 'linkTag', 'linkStatus',
 'linkTimingNow', 'linkTimingWait', 'linkTrigHttp', 'linkTrigMqtt', 'linkTrigIr',
 'linkTypeMode', 'linkTypeColor', 'linkTypeBright', 'linkTypeSpeed', 'linkTypeTimer',
 'linkTypeMusic'].forEach(mkEl);

// 自动保存用到的定时器与 fetch
const pending = [];
function fakeSetTimeout(fn, ms) { pending.push(fn); return pending.length; }
function fakeClearTimeout() { pending.length = 0; }
async function flushTimer() {
  const fns = pending.splice(0, pending.length);
  for (const fn of fns) fn();
  await new Promise(r => setImmediate(r));
  await new Promise(r => setImmediate(r));
}

const requests = [];
const ctx = {
  document: { getElementById: id => els[id] || null, activeElement: null },
  console, Date, Math, JSON, URLSearchParams, Promise, setImmediate,
  setTimeout: fakeSetTimeout, clearTimeout: fakeClearTimeout,
  fetch: (u) => {
    requests.push(u);
    return Promise.resolve({ ok: true, text: () => Promise.resolve('联控配置已保存') });
  },
};
ctx.window = ctx;
vm.createContext(ctx);
vm.runInContext(frag, ctx);
ctx.fetchCurrentState = function () {};   // 自动保存成功后会回读一次，测试里替掉
vm.runInContext(fragAuto, ctx);

// 设备当前状态：联控是关的，5 个目标位，分开关默认"关"（不同步）
const deviceState = {
  linkEnabled: false, linkTiming: 0, linkTrigger: 7, linkMax: 5,
  linkTargets: [{ ip: '', types: 63, enabled: false }, { ip: '', types: 63, enabled: false },
                { ip: '', types: 63, enabled: false }, { ip: '', types: 63, enabled: false },
                { ip: '', types: 63, enabled: false }],
};

ctx.fillLinkConfig(deviceState);
assert.strictEqual(ctx.linkCfg.enabled, false);
assert.strictEqual(els.linkEnable.checked, false);
assert.strictEqual(els.linkTag.textContent, '已关闭');
assert.strictEqual(els.linkTargetOn.checked, false, '分开关默认应回填为"关"');
assert.strictEqual(els.linkIndexText.textContent, '1 / 5');

// ---------- 复现原 bug：拨上总开关后轮询不能冲掉 ----------
els.linkEnable.checked = true;
ctx.linkCfg.enabled = true;
ctx.linkDirty = true;
for (let i = 0; i < 5; i++) ctx.fillLinkConfig(deviceState);
assert.strictEqual(ctx.linkCfg.enabled, true, 'BUG 回归：轮询把未保存的总开关冲回了旧值');
assert.strictEqual(els.linkEnable.checked, true, 'BUG 回归：开关视觉被冲掉');
console.log('3) 脏标记拦在赋值之前（原 bug 已修）OK');

// ---------- 自动保存 ----------
requests.length = 0;
ctx.markLinkDirty();
assert.strictEqual(els.linkStatus.textContent, '正在保存…', '修改时应先显示"正在保存"');
assert.strictEqual(pending.length, 1, '应排上一次防抖保存');
await flushTimer();

assert.strictEqual(requests.length, 1, '自动保存应发出一次请求');
const q = new URLSearchParams(requests[0].split('?')[1]);
assert.strictEqual(q.get('linkenabled'), '1', '总开关必须送出 linkenabled=1');
assert.strictEqual(q.get('linktrigger'), '7');
assert.strictEqual(q.get('linkon0'), '0', '分开关默认关 → linkon0=0');
assert.strictEqual(q.get('linktypes0'), '63', '6 类全勾 = 63（不含灯珠数/外设开关）');
assert.strictEqual(els.linkStatus.textContent, '联控配置已保存', '成功后应显示"联控配置已保存"');
assert.strictEqual(ctx.linkDirty, false, '保存成功后应清脏标记');
assert.ok(ctx.linkHoldUntil > Date.now(), '保存成功后应进入保护窗');
console.log('4) 自动保存参数 + 状态行 OK');

// ---------- 分开关：打开当前目标 → linkon0=1 ----------
els.linkTargetOn.checked = true;
ctx.markLinkDirty();
await flushTimer();
const q2 = new URLSearchParams(requests[requests.length - 1].split('?')[1]);
assert.strictEqual(q2.get('linkon0'), '1', '分开关打开应送出 linkon0=1');
assert.strictEqual(els.linkStatus.textContent, '联控配置已保存');
console.log('5) 分开关 linkon0=1 OK');

// ---------- IP 格式不对：不提交、状态行报错、脏标记保留 ----------
requests.length = 0;
els.linkIp.value = '192.168';
ctx.markLinkDirty();
await flushTimer();
assert.strictEqual(requests.length, 0, 'IP 格式不对时不应发出请求');
assert.ok(/IP 格式不对/.test(els.linkStatus.textContent), '应提示 IP 格式不对');
assert.strictEqual(ctx.linkDirty, true, 'IP 没改对前脏标记要留着');
// 改对之后再触发一次就能存
els.linkIp.value = '192.168.2.39';
ctx.markLinkDirty();
await flushTimer();
assert.strictEqual(requests.length, 1, 'IP 改对后应重新提交');
const q3 = new URLSearchParams(requests[0].split('?')[1]);
assert.strictEqual(q3.get('linkip0'), '192.168.2.39');
console.log('6) IP 校验 + 改对后重试 OK');

// ---------- 保存成功后的保护窗 ----------
ctx.linkDirty = false;
ctx.linkHoldUntil = Date.now() + 1200;
const stale = Object.assign({}, deviceState, { linkEnabled: false });
ctx.fillLinkConfig(stale);
assert.strictEqual(ctx.linkCfg.enabled, true, '保护窗内旧响应不应盖掉刚保存的值');
ctx.linkHoldUntil = 0;
const fresh = Object.assign({}, deviceState, { linkEnabled: true });
ctx.fillLinkConfig(fresh);
assert.strictEqual(ctx.linkCfg.enabled, true);
assert.strictEqual(els.linkTag.textContent, '已开启');
console.log('7) 保存后保护窗 + 状态标签 OK');

// ---------- collectLinkTarget 只收 6 类 ----------
els.linkTypeMode._cls.add('on'); els.linkTypeColor._cls.add('on');
els.linkTypeBright._cls.add('on'); els.linkTypeSpeed._cls.add('on');
els.linkTypeTimer._cls.add('on'); els.linkTypeMusic._cls.add('on');
els.linkTargetOn.checked = true;
els.linkIp.value = '192.168.2.252';
ctx.collectLinkTarget();
assert.strictEqual(ctx.linkTargets[0].types, 63, '只应收集到 6 类 = 63');
assert.strictEqual(ctx.linkTargets[0].enabled, true);
assert.strictEqual(ctx.linkTargets[0].ip, '192.168.2.252');
console.log('8) collectLinkTarget 只收 6 类 + 分开关 OK');

// 关掉的场景
ctx.linkDirty = false;
ctx.fillLinkConfig(deviceState);
assert.strictEqual(els.linkTag.textContent, '已关闭');
assert.strictEqual(els.linkEnable.checked, false);
console.log('9) 关闭状态回填 OK');

// ---------- 新装/未配置：分开关默认"关"（collectLinkTarget 也要送 0） ----------
ctx.linkTargets = [{ ip: '', types: 63, enabled: false }];
els.linkTargetOn.checked = false;
ctx.collectLinkTarget();
assert.strictEqual(ctx.linkTargets[0].enabled, false, '默认应收集到 enabled=false');
console.log('10) 分开关默认关 OK');

// ---------- 加载时"一闪"修复：排版前藏起来，排版完再显示 + 提前 reveal + 逐张飞入 ----------
assert.ok(/\.grid\{display:block!important;position:relative;visibility:hidden\}/.test(html),
          '排版前 .grid 应隐藏（否则先画出一横排 + 横向滚动条）');
assert.ok(!html.includes('.grid>section.p{position:absolute'),
          '排版前卡片不能钉在左上角，要按普通文档流竖着排');
assert.ok(!/@keyframes up_sk\d\{from\{opacity:0;transform:/.test(html),
          '入场动画不能再带动 transform（会覆盖瀑布流定位，卡片会堆到左上角）');
assert.ok(/@keyframes up_sk0\{from\{opacity:0;translate:0 22px\}\}/.test(html),
          '皮肤入场动画要保留位移（用独立 translate 属性）');
assert.ok(/layout\(false\);\s*\n\s*grid\.style\.visibility='visible'/.test(html),
          '必须在排版完成之后才显示 grid');
assert.ok(/_ps=grid\.querySelectorAll\('section\.p'\)/.test(html) && /IntersectionObserver/.test(html),
          '要逐张飞入：靠 IntersectionObserver 在卡片进视口时才触发');
assert.ok(/\.grid>section\.p\{opacity:0\}/.test(html), '卡片默认应藏起来（opacity:0），否则会一次性全弹出来');
assert.ok(/\.grid>section\.p\.fly\{opacity:1;animation:flyTL/.test(html), '.fly 触发的应该是从左上角飞入的动画');
assert.ok(/@keyframes flyTL\{from\{opacity:0;translate:-56px -40px\}\}/.test(html), '桌面端要从左上角飞入');
assert.ok(/@media\(max-width:520px\)\{\.grid>section\.p\.fly\{animation-name:flyL\}\}/.test(html),
          '手机端要换成"从左边飞入"');
assert.ok(/@keyframes flyL\{from\{opacity:0;translate:-72px 0\}\}/.test(html), '手机端 keyframes 应是纯横向位移');
assert.strictEqual((html.match(/\.msd \.p:not\(\.fly\)\{animation:none!important\}/g) || []).length, 6,
          '1 秒后的 .msd 兜底不能把已经触发的 .fly 动画也掐掉');
const iSkin = html.indexOf('/* ── 皮肤切换 ── */');
const iMason = html.indexOf('平滑瀑布流');
const iMain = html.indexOf('设备给的是');
assert.ok(iSkin > -1 && iSkin < iMain, '皮肤脚本必须排在主脚本之前，否则要等整页下载完才显示');
assert.ok(iMason > -1 && iMason < iMain, '瀑布流必须排在主脚本之前，否则空白要等整页下载完才结束');
console.log('11) 加载一闪修复 + 提前 reveal + 入场动画 OK');

console.log('\n联控网页回归测试全部通过 ✅');
})().catch(e => { console.error(e); process.exit(1); });
