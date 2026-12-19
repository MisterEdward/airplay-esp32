// SPDX-License-Identifier: GPL-3.0-or-later
// Browser tests for the standalone tools. All device requests are mocked.
const { chromium } = require('playwright');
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
  const browser = await chromium.launch({headless:true});
  try {
    const page = await browser.newPage({viewport:{width:1100,height:800}});
    const errors=[], posts=[];
    let eq=initial(), fail=false;
    page.on('pageerror', e=>errors.push(e.message));
    page.on('dialog', d=>d.accept());
    await page.route('**/*', async route=>{
      const req=route.request(), url=new URL(req.url()), p=url.pathname;
      if(url.host!=='fable.test'){errors.push('External request '+url.host);return route.abort();}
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
    await page.waitForFunction(()=>document.querySelector('#ab').textContent==='Bypass EQ');
    await page.locator('summary').click();
    await page.locator('#preamp').fill('-4');
    await page.locator('#tab1').click();
    await page.locator('#preamp').fill('-2');
    await page.locator('#tab0').click();
    assert.equal(await page.locator('#preamp').inputValue(),'-4');
    await page.getByRole('button',{name:'Apply',exact:true}).click();
    await page.waitForFunction(()=>document.querySelector('#band-msg').textContent.includes('Applied'));
    assert.equal(posts.at(-1).channels[0].preamp_db,-4);
    assert.equal(posts.at(-1).channels[1].preamp_db,-2);
    await page.locator('#ab').click();
    await page.waitForFunction(()=>document.querySelector('#ab').textContent==='Enable EQ');
    fail=true;
    await page.locator('.preset').first().click();
    await page.waitForFunction(()=>document.querySelector('#preset-msg').textContent.includes('Could not'));
    fail=false;
    await page.locator('#rew-file').setInputFiles({name:'filters.txt',mimeType:'text/plain',buffer:Buffer.from('Filter Settings file')});
    await page.waitForFunction(()=>document.querySelector('#rew-msg').textContent.includes('Imported'));
    const dl=page.waitForEvent('download');await page.getByRole('button',{name:'Export',exact:true}).click();await dl;
    for(const width of [320,390,800,1100]){
      await page.setViewportSize({width,height:800});
      assert(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth+1),'EQ overflow at '+width);
    }
    await page.goto('http://fable.test/logs');
    await page.waitForFunction(()=>document.querySelector('#log').textContent.includes('hello'));
    await page.locator('#filter').fill('[');
    assert.equal(await page.locator('#filter').evaluate(e=>e.validationMessage),'Invalid regular expression');
    await page.locator('#filter').fill('hello');
    await page.locator('#pause-btn').click();await page.getByRole('button',{name:'Clear',exact:true}).click();
    await page.locator('#pause-btn').click();
    await page.goto('http://fable.test/speedtest');
    await page.locator('#b-dl').click();
    await page.waitForFunction(()=>document.querySelector('#log').textContent.includes('download'));
    await page.locator('#b-ul').click();
    await page.waitForFunction(()=>document.querySelector('#log').textContent.includes('upload'));
    await page.locator('#b-ping').click();
    await page.waitForFunction(()=>document.querySelector('#log').textContent.includes('ping n=20'));
    for(const width of [320,390,800,1100]){
      await page.setViewportSize({width,height:800});
      assert(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth+1),'Speedtest overflow at '+width);
    }
    await page.goto('http://fable.test/eq');
    assert.deepEqual(errors,[]);
    console.log('Passed EQ editing, failure and export, logs, speed tests and responsive tools.');
  }finally{await browser.close();}
})().catch(e=>{console.error(e);process.exitCode=1;});
