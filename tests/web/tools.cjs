// SPDX-License-Identifier: GPL-3.0-or-later
// Browser tests for the Sound view and standalone tools. All device requests are mocked.
const browserType = require('playwright')[process.env.FABLE_BROWSER || 'chromium'];
const assert = require('node:assert/strict');
const path = require('node:path');
const root = path.resolve(__dirname, '../../data/www');
const initial = () => ({
  enabled: true, active: true, max_bands: 16, rate: 48000,
  grid: [20,100,1000,10000,20000],
  channels: [0,1].map(() => ({preamp_db:0,applied_preamp_db:0,
    bands:[{type:'PK',fc:100,gain:-3,q:1}],response:[0,-3,0,0,0]}))
});
(async () => {
  const browser = await browserType.launch({headless:true});
  try {
    const page = await browser.newPage({viewport:{width:1100,height:800}});
    const errors=[], posts=[];
    let eq=initial(), fail=false;
    page.on('pageerror', e=>errors.push(e.message));
    page.on('dialog', d=>d.accept());
    await page.route('**/*', async route=>{
      const req=route.request(), url=new URL(req.url()), p=url.pathname;
      if(url.host!=='fable.test'){errors.push('External request '+url.host);return route.abort();}
      if(p==='/')return route.fulfill({path:path.join(root,'index.html'),contentType:'text/html'});
      if(p==='/api/system/info')return route.fulfill({json:{success:true,info:{wifi_connected:true}}});
      if(p==='/api/status')return route.fulfill({json:{success:true,output:{source:'idle'}}});
      if(['/peq','/logs','/speedtest','/eq'].includes(p)){
        return route.fulfill({path:path.join(root,p.slice(1)+'.html'),contentType:'text/html'});
      }
      if(p==='/api/peq'){
        if(req.method()==='POST'){
          const body=req.postDataJSON();posts.push(body);
          if(fail)return route.fulfill({status:503,body:'Unavailable'});
          if(body.enabled!==undefined)eq.enabled=body.enabled;
          if(body.channels){
            const ch=body.channels;
            eq.channels=[0,1].map(i=>({...eq.channels[i],...ch[ch.length===1?0:i]}));
          }
          return route.fulfill({json:{success:true,saved:true}});
        }
        return route.fulfill({json:eq});
      }
      if(p==='/api/peq/import')return route.fulfill({json:{success:true,bands:2,skipped:0}});
      if(p==='/api/logs/level')return route.fulfill({json:{success:true,tags:[{tag:'*',level:'info'}],journal_bytes:1024,max_compiled:'debug'}});
      if(p==='/api/speedtest/ping')return route.fulfill({body:'ok'});
      if(p==='/api/speedtest/download')return route.fulfill({body:Buffer.alloc(Number(url.searchParams.get('bytes')))});
      if(p==='/api/speedtest/upload')return route.fulfill({body:'ok'});
      errors.push('Unexpected request '+p);return route.abort();
    });
    await page.routeWebSocket('**/ws/logs', ws=>{
      ws.send('I (123) test: hello\n');
      ws.onMessage(()=>{});
    });
    await page.goto('http://fable.test/peq');
    await page.waitForFunction(()=>document.querySelector('#bypass').textContent==='Bypass EQ');
    assert.equal(new URL(page.url()).hash,'#sound');
    await page.locator('#preamp').fill('-4');
    await page.evaluate(()=>window.sameDocument=true);
    await page.locator('nav [data-page=listen]').click();
    await page.locator('nav [data-page=sound]').click();
    await page.goBack();
    await page.locator('#scene:not([inert])').waitFor();
    await page.goForward();
    await page.locator('#sound-view:not([inert])').waitFor();
    assert(await page.evaluate(()=>window.sameDocument));
    assert.equal(await page.locator('#preamp').inputValue(),'-4');
    await page.locator('#right').click();
    await page.locator('#preamp').fill('-2');
    await page.locator('#left').click();
    assert.equal(await page.locator('#preamp').inputValue(),'-4');
    await page.getByRole('button',{name:'Apply filters',exact:true}).click();
    await page.waitForFunction(()=>document.querySelector('#filter-msg').textContent.includes('Applied'));
    assert.equal(posts.at(-1).channels[0].preamp_db,-4);
    assert.equal(posts.at(-1).channels[1].preamp_db,-2);
    await page.locator('#bypass').click();
    await page.waitForFunction(()=>document.querySelector('#bypass').textContent==='Enable EQ');
    fail=true;
    await page.locator('#profiles button').first().click();
    await page.waitForFunction(()=>document.querySelector('#peq-msg').textContent.includes('503'));
    fail=false;
    await page.locator('#rew').setInputFiles({name:'filters.txt',mimeType:'text/plain',buffer:Buffer.from('Filter Settings file')});
    await page.locator('#import').click();
    await page.waitForFunction(()=>document.querySelector('#rew-msg').textContent.includes('Imported'));
    const dl=page.waitForEvent('download');await page.getByRole('button',{name:'Export selected channel',exact:true}).click();await dl;
    for(const width of [320,390,800,1100]){
      await page.setViewportSize({width,height:800});
      assert(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth+1),'EQ overflow at '+width);
    }
    await page.goto('http://fable.test/logs');
    await page.waitForFunction(()=>document.querySelector('#terminal').textContent.includes('hello'));
    await page.locator('#log-filter').fill('[');
    assert.equal(await page.locator('#log-filter').evaluate(e=>e.validationMessage),'Invalid expression');
    await page.locator('#log-filter').fill('hello');
    await page.locator('#pause').click();await page.getByRole('button',{name:'Clear view',exact:true}).click();
    await page.locator('#pause').click();
    await page.goto('http://fable.test/speedtest');
    await page.locator('#download').click();
    await page.waitForFunction(()=>document.querySelector('#test-record').textContent.includes('Download ·'));
    await page.locator('#upload').click();
    await page.waitForFunction(()=>document.querySelector('#test-record').textContent.includes('Upload ·'));
    await page.locator('#ping').click();
    await page.waitForFunction(()=>document.querySelector('#test-record').textContent.includes('Latency test completed'));
    for(const width of [320,390,800,1100]){
      await page.setViewportSize({width,height:800});
      assert(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth+1),'Speedtest overflow at '+width);
    }

    await page.goto('http://fable.test/eq');
    assert.deepEqual(errors,[]);
    console.log('Passed EQ editing, failure and export, logs, speed tests and responsive tools.');
  }finally{await browser.close();}
})().catch(e=>{console.error(e);process.exitCode=1;});
