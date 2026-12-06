import { expect, it } from 'vitest';
import { JSDOM } from 'jsdom';
import { buildPreviewDocument, nativePreviewShell, previewNavigationAllowed } from '../packages/client-shared/src/preview-runtime.js';
import { rewritePreviewContent } from './go-preview.js';

it('lets native previews navigate to a sibling directory in the same Relay preview', () => {
  const origin = 'http://relay.example:8899';
  const preview = `${origin}/v1/previews/${'a'.repeat(64)}/`;
  const entry = `${preview}ui-references/collection-preview/index.html?mode=app`;
  expect(previewNavigationAllowed(entry, preview+'ui-references/stringers/index.html#style')).toBe(true);
  expect(previewNavigationAllowed(entry, preview)).toBe(true);
  expect(previewNavigationAllowed(entry, `${origin}/v1/previews/${'b'.repeat(64)}/index.html`)).toBe(false);
  expect(previewNavigationAllowed(entry, preview.replace(origin, 'https://other.example')+'index.html')).toBe(false);
  expect(previewNavigationAllowed(undefined, 'about:srcdoc')).toBe(true);
  expect(previewNavigationAllowed(undefined, preview)).toBe(false);
});

it.each([false, true])('keeps native fullscreen previews at viewport height while forwarding interactions (remote=%s)', remote => {
  const messages: Record<string, unknown>[] = [];
  const dom = new JSDOM(nativePreviewShell(remote ? 'https://relay.example/preview/' : '<button>内容</button>', 'viewport', remote, true), {
    runScripts: 'dangerously',
    beforeParse(window) { Object.assign(window, { ReactNativeWebView: { postMessage: (value: string) => messages.push(JSON.parse(value)) } }); },
  });
  try {
    const { window } = dom;
    const frame = window.document.querySelector('iframe')!;
    const receive = (data: Record<string, unknown>, source = frame.contentWindow as unknown as Window) => window.dispatchEvent(new window.MessageEvent('message', { source, data }));
    receive({ channel: 'viewport', type: 'height', height: 120 });
    receive({ channel: 'viewport', type: 'height', height: 2400 });
    expect(window.getComputedStyle(frame).height).toBe('100%');
    const state = { channel: 'viewport', type: 'state', id: 'save', state: { modelContent: { count: 2 }, privateContent: null } };
    receive(state);
    expect(messages).toContainEqual(state);
    receive({ channel: 'wrong', type: 'state' });
    receive(state, window as unknown as Window);
    expect(messages).toHaveLength(3);
    expect(frame.getAttribute('sandbox')).toBe('allow-scripts allow-forms');
    expect(window.document.querySelector('meta[name="viewport"]')?.getAttribute('content')).toBe('width=device-width,initial-scale=1');
  } finally { dom.window.close(); }
});

it('keeps the inline native frame inside its host viewport rather than resizing it twice', () => {
  const dom = new JSDOM(nativePreviewShell('<button>内容</button>', 'inline'), {
    runScripts: 'dangerously', beforeParse(window) { Object.assign(window, { ReactNativeWebView: { postMessage() {} } }); },
  });
  try {
    const { window } = dom;
    const frame = window.document.querySelector('iframe')!;
    const height = (value: number) => window.dispatchEvent(new window.MessageEvent('message', { source: frame.contentWindow as unknown as Window, data: { channel: 'inline', type: 'height', height: value } }));
    for (const value of [180, 20, 5000, NaN]) {
      height(value); expect(window.getComputedStyle(frame).height).toBe('100%');
    }
  } finally { dom.window.close(); }
});

it('runs the dashboard interaction, restores state, applies Tweak changes and sends a feedback draft', async () => {
  const messages: Record<string, unknown>[]=[];
  const html=buildPreviewDocument(`<div id="dashboard" aria-label="Dashboard"><button id="next">切换</button><span id="result"></span></div><script>
    const state={radius:8};const root=document.getElementById('dashboard');
    function render(){root.style.borderRadius=state.radius+'px';document.getElementById('result').textContent=String(window.openai.widgetState.modelContent.count);}
    render();const tweak=new Tweak({container:root,onChange:render});tweak.addSlider(state,'radius',{label:'圆角',min:0,max:24});
    document.getElementById('next').onclick=()=>{window.openai.setWidgetState({modelContent:{count:2},privateContent:{panel:'private'}}).catch(()=>{});render();};
  </script>`,'test-channel',{modelContent:{count:1},privateContent:null});
  const dom=new JSDOM(html,{runScripts:'dangerously',pretendToBeVisual:true,beforeParse(window){
    window.TextEncoder=TextEncoder;
    window.ResizeObserver=class {observe(){} unobserve(){} disconnect(){}};
    window.postMessage=(message: Record<string,unknown>)=>{messages.push(message);};
  }});
  try {
    const {window}=dom;
    const source=window as unknown as Window;
    expect(window.document.getElementById('result')!.textContent).toBe('1');
    window.document.getElementById('next')!.click();
    expect(window.document.getElementById('result')!.textContent).toBe('2');
    const write=messages.find(message=>message.type==='state')!;
    window.dispatchEvent(new window.MessageEvent('message',{source,data:{channel:'test-channel',type:'state-result',id:write.id,ok:true}}));
    const list=messages.find(message=>message.type==='controls')!.controls as {id:string}[];
    window.dispatchEvent(new window.MessageEvent('message',{source,data:{channel:'wrong',type:'tweak',id:list[0]!.id,value:24}}));
    expect(window.document.getElementById('dashboard')!.style.borderRadius).toBe('8px');
    window.dispatchEvent(new window.MessageEvent('message',{source,data:{channel:'test-channel',type:'tweak',id:list[0]!.id,value:18}}));
    expect(window.document.getElementById('dashboard')!.style.borderRadius).toBe('18px');
    window.dispatchEvent(new window.MessageEvent('message',{source,data:{channel:'test-channel',type:'annotate',enabled:true}}));
    window.document.getElementById('next')!.click();
    expect(messages.find(message=>message.type==='selection')).toMatchObject({selector:'#next',tag:'button',text:'切换'});
    const latest=messages.filter(message=>message.type==='controls').at(-1)!.controls as {id:string;label:string;group:string}[];
    const size=latest.find(control=>control.label==='字号'&&control.group.includes('#next'))!;
    window.dispatchEvent(new window.MessageEvent('message',{source,data:{channel:'test-channel',type:'tweak',id:size.id,value:22}}));
    expect(window.document.getElementById('next')!.style.fontSize).toBe('22px');
    window.eval('window.openai.sendFollowUpMessage({prompt:"修改当前布局",title:"反馈"})');
    expect(messages.find(message=>message.type==='follow-up')).toMatchObject({prompt:'修改当前布局'});
  } finally {dom.window.close();}
});

it('maps browser API and HMR traffic once, including relative paths and Relay-derived socket URLs', () => {
  const prefix = '/v1/previews/' + 'a'.repeat(64) + '/';
  const requests: unknown[] = [], sockets: string[] = [], xhr: string[] = [];
  const html = rewritePreviewContent('<html><head></head><body><script>fetch("/api");</script></body></html>', 'text/html', prefix, 'http://localhost:5173', '/nested/page.html');
  const dom = new JSDOM(html, {
    runScripts: 'dangerously', url: 'https://relay.example' + prefix + 'nested/page.html',
    beforeParse(window) {
      Object.assign(window, {
        Request,
        fetch: (value: unknown) => { requests.push(value); return Promise.resolve(); },
        WebSocket: class { constructor(url: string) { sockets.push(String(url)); } },
        XMLHttpRequest: class { open(_method: string, url: string) { xhr.push(url); } },
      });
    },
  });
  try {
    const { window } = dom;
    expect(requests[0]).toBe(prefix + 'api');
    window.eval(`fetch(${JSON.stringify(prefix + 'api')});fetch('api?q=1');fetch(new URL('/api',location.href));fetch(new Request('http://localhost:5173/api'));new XMLHttpRequest().open('POST','api');`);
    expect(requests.slice(1,4)).toEqual([prefix + 'api', prefix + 'nested/api?q=1', prefix + 'api']);
    expect((requests[4] as Request).url).toBe('https://relay.example' + prefix + 'api');
    expect(xhr).toEqual([prefix + 'nested/api']);
    expect(window.document.baseURI).toBe('https://relay.example' + prefix + 'nested/page.html');
    window.eval(`new WebSocket('ws://localhost:5173/?token=hmr');new WebSocket('wss://relay.example/?token=hmr');new WebSocket('wss://relay.example${prefix}?token=hmr');new WebSocket('wss://relay.example${prefix}__socket?path=%2F');new WebSocket('wss://external.example/socket');`);
    const mapped = 'wss://relay.example' + prefix + '__socket?path=%2F%3Ftoken%3Dhmr';
    expect(sockets).toEqual([mapped, mapped, mapped, 'wss://relay.example' + prefix + '__socket?path=%2F', 'wss://external.example/socket']);
    window.eval("fetch('https://external.example/api')");
    expect(requests.at(-1)).toBe('https://external.example/api');
  } finally { dom.window.close(); }
});

it('loads runtime assets and resolves API requests against the upstream document base', async () => {
  const prefix = '/v1/previews/' + 'a'.repeat(64) + '/';
  const relay = 'https://relay.example';
  const requests: string[] = [];
  const html = rewritePreviewContent('<html><head><base href="/app/"></head><body></body></html>', 'text/html', prefix, 'http://localhost:5173', '/demo/nested/');
  const dom = new JSDOM(html, {
    runScripts: 'dangerously', url: relay + prefix + 'demo/nested/',
    beforeParse(window) {
      Object.assign(window, { Request, fetch: async (url: string) => { requests.push(url); } });
    },
  });
  try {
    const { window } = dom;
    const { document } = window;
    expect(document.baseURI).toBe(relay + prefix + 'app/');
    const img = new window.Image();
    img.src = '/assets/logo.svg?variant=2#icon';
    expect(img.src).toBe(relay + prefix + 'assets/logo.svg?variant=2#icon');
    const link = document.createElement('link');
    link.setAttribute('HREF', 'http://localhost:5173/assets/theme.css');
    expect(link.href).toBe(relay + prefix + 'assets/theme.css');
    const frame = document.createElement('iframe');
    frame.src = '/details/overview.html?mode=full#item';
    expect(frame.src).toBe(relay + prefix + 'details/overview.html?mode=full#item');
    frame.setAttribute('src', 'http://localhost:5173/details/compact.html');
    expect(frame.src).toBe(relay + prefix + 'details/compact.html');
    frame.src = 'details.html';
    expect(frame.src).toBe(relay + prefix + 'app/details.html');
    img.src = 'relative.png';
    expect(img.getAttribute('src')).toBe('relative.png');
    expect(img.src).toBe(relay + prefix + 'app/relative.png');
    for (const url of [relay + prefix + 'a.png', 'http://localhost:4000/a.png', 'https://cdn.example/a.png', 'data:image/png;base64,AA==', 'blob:' + relay + '/abc']) {
      img.setAttribute('src', url);
      expect(img.getAttribute('src')).toBe(url);
    }
    await window.fetch('data.json');
    await window.fetch('../../../root.json');
    expect(requests).toEqual([prefix + 'app/data.json', prefix + 'root.json']);
  } finally { dom.window.close(); }
});

it('lets a sandboxed app read an optional cookie before opening its WebSocket', () => {
  const prefix = '/v1/previews/' + 'a'.repeat(64) + '/';
  const sockets: string[] = [];
  const html = rewritePreviewContent(`<html><head></head><body><script>
    document.cookie = 'app=value';
    window.cookieValue = document.cookie;
    new WebSocket('ws://localhost:8501/_stcore/stream', ['streamlit', document.cookie || 'PLACEHOLDER_AUTH_TOKEN']);
  </script></body></html>`, 'text/html', prefix, 'http://localhost:8501');
  const dom = new JSDOM(html, {
    runScripts: 'dangerously', url: 'https://relay.example' + prefix,
    beforeParse(window) {
      Object.defineProperty(window.document, 'cookie', {
        configurable: true,
        get() { throw new window.DOMException('The document is sandboxed', 'SecurityError'); },
        set() { throw new window.DOMException('The document is sandboxed', 'SecurityError'); },
      });
      Object.assign(window, { WebSocket: class { constructor(url: string) { sockets.push(String(url)); } } });
    },
  });
  try {
    expect((dom.window as unknown as {cookieValue:string}).cookieValue).toBe('');
    expect(sockets).toEqual(['wss://relay.example' + prefix + '__socket?path=%2F_stcore%2Fstream']);
    expect(buildPreviewDocument(html, 'test', null, true)).not.toContain('allow-same-origin');
  } finally { dom.window.close(); }
});
