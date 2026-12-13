const fs = require('fs');
const vm = require('vm');
const assert = require('assert');
class Element {
  constructor(tag) { this.tag = tag; this.children = []; this.attributes = {}; this.style = {}; }
  appendChild(child) { this.children.push(child); }
  replaceChildren() { this.children = []; }
  setAttribute(k,v) { this.attributes[k] = v; }
}
const box = new Element('div');
const source = fs.readFileSync(require('path').join(__dirname, '../web_ui/app.js'),'utf8');
const begin = source.indexOf('  function renderSearchSources(');
const end = source.indexOf('  function connectWs()',begin);
const context = { URL, $: () => box, document: { createElement: t => new Element(t), createTextNode: text => ({tag:'#text',text}) } };
vm.createContext(context);
vm.runInContext(source.slice(begin,end), context);
context.renderSearchSources({ok:true, engine:'openai_web_search', answer:'<img onerror=alert(1)> [NASA](https://nasa.gov/) [bad](javascript:alert(1))',results:[
  {url:'https://nasa.gov/',title:'<script>bad</script>'}, {url:'javascript:alert(1)',title:'bad'}, {url:'data:text/html,bad',title:'bad'}
]});
const flatten = n => [n,...n.children?.flatMap(flatten)||[]];
let nodes = flatten(box);
assert.equal(nodes.filter(n=>n.tag==='a').length,2);
assert(nodes.filter(n=>n.tag==='a').every(n=>n.href==='https://nasa.gov/' && n.rel==='noopener noreferrer'));
assert(!nodes.some(n=>n.tag==='img' || n.tag==='script'));
assert(nodes.some(n=>n.tag==='#text' && n.text.includes('<img onerror')));
context.renderSearchSources({ok:true, engine:'google_search', answer:'Ответ',results:[],searchSuggestionsHtml:'<script>parent.alert(1)</script>'});
nodes = flatten(box);
const frame = nodes.find(n=>n.tag==='iframe');
assert(frame && !frame.attributes.sandbox.includes('allow-scripts') && !frame.attributes.sandbox.includes('allow-same-origin'));
console.log('PASS sources UI: clickable citations, URL validation, inert HTML, sandboxed Google suggestions');
