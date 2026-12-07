// 网页 <script> 语法 + HTML 标签平衡检查
// 用 node vm.Script 逐块验语法（不能靠肉眼看，PowerShell 读中文还会乱码）
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const ino = fs.readFileSync(path.join(__dirname, '..', 'LAND_LED', 'LAND_LED.ino'), 'utf8');
const m = ino.match(/const char index_html\[\] PROGMEM = R"rawliteral\(([\s\S]*?)\)rawliteral";/);
if (!m) { console.error('找不到 index_html'); process.exit(1); }
const html = m[1];

const blocks = html.match(/<script>[\s\S]*?<\/script>/g) || [];
blocks.forEach((s, i) => {
  const code = s.replace(/^<script>/, '').replace(/<\/script>$/, '');
  new vm.Script(code);           // 语法不对会直接抛
  console.log('script[' + i + '] 语法 OK（' + code.length + ' 字符）');
});

const count = re => (html.match(re) || []).length;
const secO = count(/<section\b/g), secC = count(/<\/section>/g);
const divO = count(/<div\b/g), divC = count(/<\/div>/g);
console.log('section ' + secO + '/' + secC + '  div ' + divO + '/' + divC);
if (secO !== secC) { console.error('section 标签不平衡'); process.exit(1); }
if (divO !== divC) { console.error('div 标签不平衡'); process.exit(1); }
console.log('HTML 标签平衡 OK');
