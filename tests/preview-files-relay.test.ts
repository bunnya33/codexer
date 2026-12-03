import { mkdir, mkdtemp, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { expect, it } from 'vitest';
import { PcAgent } from '../apps/pc-agent/src/agent';
import { testAccount, testAgent } from './account-helpers';
import { createRelay, RelayStore } from './go-relay';
import { FakeDesktop, waitFor } from './helpers';

it('opens an existing HTML citation as a private site including files never cited in the thread', async () => {
  const directory = await mkdtemp(join(tmpdir(), 'codexer-preview-files-'));
  const entry = join(directory, '示例 page.html').replaceAll('\\', '/');
  const store = await RelayStore.open(), app = await createRelay({store}), desktop = new FakeDesktop();
  let agent: PcAgent | undefined;
  try {
    await mkdir(join(directory, 'assets'));
    await writeFile(entry, '<!doctype html><html><head><link rel="stylesheet" href="./assets/site.css"></head><body><img id="logo" src="./assets/logo.svg"><button id="run">Run</button><output></output><script type="module" src="./assets/app.js"></script></body></html>');
    await writeFile(join(directory, 'assets/site.css'), 'body{--preview-loaded:yes;background-image:url(/assets/logo.svg)}');
    await writeFile(join(directory, 'assets/logo.svg'), '<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8"/>');
    await writeFile(join(directory, 'assets/app.js'), 'import {label} from "/assets/label.mjs"; document.querySelector("button").onclick=async()=>{document.querySelector("output").textContent=label+(await (await fetch("./assets/data.json")).json()).value};');
    await writeFile(join(directory, 'assets/label.mjs'), 'export const label="Answer ";');
    await writeFile(join(directory, 'assets/data.json'), '{"value":42}');
    const bytes = Buffer.from([0, 3, 0, 255]);
    await writeFile(join(directory, 'assets/raw.bin'), bytes);
    await writeFile(join(directory, '.private.json'), '{"private":true}');
    const account = await testAccount(store), other = await testAccount(store, 'Other'), registered = await testAgent(store, account.id);
    const turns = desktop.state.turnHistory as {history:{entitiesByKey:Record<string,{items:unknown[]}>}};
    turns.history.entitiesByKey['turn-key']!.items = [{id:'old',type:'agentMessage',text:'[旧预览](<' + entry + '>)'}];
    await desktop.start();
    const base = await app.listen({host:'127.0.0.1', port:0});
    const reader = {
      list: async () => ({protocolVersion:1 as const,deviceId:registered.id,generatedAt:1,projects:[],threads:[{id:'thread-test',title:'Page',cwd:null,projectId:null,updatedAt:1,archived:false}]}),
      history: async () => ({threadId:'thread-test',generatedAt:1,nextCursor:null,turns:[]}),
    };
    agent = new PcAgent({relayUrl:base,deviceId:registered.id,session:registered.token,installationId:'test',username:account.name,expiresAt:Date.now()+60000},directory,['thread-test'],desktop.endpoint,join(directory,'empty'),'desktop',reader);
    await agent.start();
    const thread = '/v1/devices/' + registered.id + '/threads/thread-test';
    const info = (path: string) => app.inject({url:thread + '/files/info?path=' + encodeURIComponent(path), headers:account.headers});
    await waitFor(async () => (await info(entry)).json().previewAssets === true);
    expect((await info(join(directory, 'assets/app.js'))).statusCode).toBe(404);
    const create = (filePath: string, headers = account.headers) => app.inject({method:'POST',url:thread + '/previews',headers,payload:{filePath,channel:'qa',clientId:'viewer'}});
    expect((await create(entry, other.headers)).statusCode).toBe(404);
    expect((await create(join(directory, 'uncited.html'))).statusCode).toBe(404);
    const result = await create(entry);
    expect(result.statusCode).toBe(200);
    const url = new URL(result.json().path, base);
    const asset = (name: string) => new URL(name, url);
    expect(decodeURI(url.pathname)).toMatch(/示例 page\.html$/);
    const html = await fetch(url);
    expect(html.headers.get('content-security-policy')).toContain('sandbox allow-scripts allow-forms');
    expect(await html.text()).toContain('assets/app.js');
    const responses = await Promise.all(Array.from({length:10}, () => fetch(asset('assets/app.js'))));
    for (const response of responses) {
      expect(response.status).toBe(200);
      expect(response.headers.get('content-type')).toContain('javascript');
      expect(await response.text()).toContain(asset('assets/label.mjs').pathname);
    }
    expect(await (await fetch(asset('assets/data.json'))).json()).toEqual({value:42});
    expect(Buffer.from(await (await fetch(asset('assets/raw.bin'))).arrayBuffer())).toEqual(bytes);
    expect((await fetch(asset('.private.json'))).status).toBe(404);
    expect((await fetch(asset('assets/missing.png'))).status).toBe(404);
    expect((await fetch(asset('assets/data.json'), {method:'POST'})).status).toBe(405);
    const lease = new URL('.', url).pathname.slice(0, -1);
    expect((await app.inject({method:'DELETE', url:lease, headers:account.headers})).statusCode).toBe(200);
    expect((await fetch(asset('assets/data.json'))).status).toBe(410);
  } finally {
    await agent?.stop(); await app.close(); await desktop.close();
    await rm(directory, {recursive:true,force:true});
  }
}, 30000);
