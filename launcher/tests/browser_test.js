const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const html = fs.readFileSync(require('node:path').join(__dirname,
  '../../board/claw/overlay/opt/claw-sdl-launcher/integration/browser-home.html'), 'utf8');
const handlers = {};
const document = {activeElement:null, title:'Browser'};
function item(x,width,y=0) {
  return {value:'', rect:{left:x,width,top:y,height:90}, focus(){document.activeElement=this;}, select(){this.selected=true;},
          getBoundingClientRect(){return this.rect;}, addEventListener(){}};
}
const field=item(0,700), open=item(720,200), links=[item(0,290,120),item(310,290,120),item(620,290,120)];
const back=item(0,200,-120); back.listeners={}; back.addEventListener=(type,callback)=>{back.listeners[type]=callback;};
document.getElementById=id=>id==='address'?field:id==='back'?back:{addEventListener(type,callback){handlers.submit=callback;}};
document.querySelector=selector=>selector==='nav a'?links[0]:open;
document.querySelectorAll=()=>links;
document.addEventListener=(type,callback)=>handlers[type]=callback;
const context=vm.createContext({document,location:{},encodeURIComponent,setTimeout:()=>{},requestAnimationFrame:callback=>callback()});
const page=[...html.matchAll(/<script>([\s\S]*?)<\/script>/g)].map(m=>m[1]).find(code=>code.includes('moveSelection'));
vm.runInContext(page,context);
const run=code=>vm.runInContext(code,context);
assert.equal(document.activeElement,links[0]); // Startup selects a quick link without opening the keyboard.
assert.equal(document.title,'Browser Home'); // Set after the first frame: browser.sh raises Firefox then.
field.focus();run("moveSelection('left')");assert.equal(document.activeElement,field);
run("moveSelection('right')");assert.equal(document.activeElement,open);
run("moveSelection('down')");assert.equal(document.activeElement,links[2]);
run("moveSelection('left')");assert.equal(document.activeElement,links[1]);
run("moveSelection('up')");assert.equal(document.activeElement,field);
// Responsive stacking: Down reaches every control in its actual visual order.
const stacked = [field, open, ...links];
stacked.forEach((control, index) => control.rect={left:0,width:400,top:100*index,height:90});
field.focus();
for (const control of stacked.slice(1)) {
  run("moveSelection('down')");assert.equal(document.activeElement,control);
}
run("moveSelection('down')");assert.equal(document.activeElement,links[2]);
for (const control of stacked.slice(0,-1).reverse()) {
  run("moveSelection('up')");assert.equal(document.activeElement,control);
}
assert.equal(run("targetUrl(' example.org/path ' )"),'https://example.org/path');
assert.equal(run("targetUrl('a game & b')"),'https://duckduckgo.com/?q=a%20game%20%26%20b');
assert.equal(run("targetUrl('  ')"),null);
assert.equal(run("targetUrl('https://example.org')"),'https://example.org');
handlers.keydown({key:'F20',preventDefault(){}});assert.equal(field.selected,true);
// Back sits above the address field and asks the bridge to return to the launcher.
field.focus();run("moveSelection('up')");assert.equal(document.activeElement,back);
back.listeners.click();assert.equal(document.title,'Browser Home · Back');
assert(!/Noto|D-pad|A  OPEN|B  EXIT|press Y/.test(html));
assert.equal([...html.matchAll(/<nav[\s\S]*?<\/nav>/g)][0][0].match(/<a /g).length, 6);
assert.match(html, /calc\(576 \* var\(--u\)\) calc\(576 \* var\(--u\)\)/);
assert.match(html, /\.archive \{ background-position: 0 calc\(-384 \* var\(--u\)\); \}/);
assert.match(html, /\.wiki \{ background-position: calc\(-192 \* var\(--u\)\) calc\(-384 \* var\(--u\)\); \}/);
const nav = html.match(/<nav[\s\S]*?<\/nav>/)[0];
assert.deepEqual([...nav.matchAll(/<a href="([^"]+)"><span class="([^"]+)" aria-hidden="true"><\/span><span>([^<]+)<\/span><\/a>/g)].map(m=>m.slice(1)), [
  ['https://www.primevideo.com/', 'icon', 'Prime Video'],
  ['https://www.youtube.com/', 'icon youtube', 'YouTube'],
  ['https://goodoldgames.dev/', 'icon gog', 'GoodOldGames.dev'],
  ['https://github.com/', 'icon github', 'GitHub'],
  ['https://archive.org/', 'icon archive', 'Internet Archive'],
  ['https://www.wikipedia.org/', 'icon wiki', 'Wikipedia'],
]);
assert(!/claude\.ai|chatgpt\.com\/codex|Claude Code|>Codex</.test(html)); // AI tools are not browser tiles
console.log('Browser spatial focus, address handling and F20 checks passed');
