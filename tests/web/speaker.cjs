// SPDX-License-Identifier: GPL-3.0-or-later
// Browser tests use synthetic data only. No speaker or external service is contacted.
const fs = require('node:fs');
const path = require('node:path');
const assert = require('node:assert/strict');
const { chromium } = require('playwright');
const root = path.resolve(__dirname, '../../data/www');
const shotDir = process.env.FABLE_SCREENSHOTS;
const status = {
  homekit:{count:1,prefer_verify:false},
  success:true,
  output:{source:'idle',envelope:'silent',dma_underruns:0},
  arbiter:{airplay_connected:false,airplay_playing:false,release_pending:false},
  airplay:{connected:false},
  now_playing:{valid:false},
  pc:{available:true,pc_state:'asleep',streaming:false,feedback_mode:'auto',wol_mac:'',volume_q15:32768},
  timing:{state:'WAIT_ANCHOR',wait:'Clock',scheduled:false,buffered_blocks:44,err_us:14,packets_dropped:0,
    dropout_count:3,dropout_ms:3956,resumed:2,recovery_requests:1,trace_lost:0,last_packet_age_ms:12,last_pcm_age_ms:8},
  ptp:{locked:false,rejoins:1,outliers:0,last_sync_age_ms:3210},
  firmware:{commit:'local',build_time:'2026-12-18',uptime_s:900}
};
const info = {success:true,info:{device_name:'Bedroom Speakers',wifi_connected:true,eth_connected:false,
  ip:'192.0.2.1',mac:'02:00:00:00:00:01',free_heap:250000,wifi_ssid:'Example network',wifi_rssi:-60,
  eq_supported:false,sub_supported:false,dual_supported:false,reset_reason:'Power on'}};
let boot=1122;
const events=[
  ['ptp_wait',3872],['tcp',76],['underrun',8]
].map(([cause,duration_ms],i)=>({id:3-i,start_ms:880000-i*145321,cause,duration_ms,ongoing:false,
  resumed:i<2,sid:30-i,epoch:3,blocks:4,packet_ms:15,ptp_ms:3210,decode_ms:12,transport:'TCP',
  attempts:i===0?1:0,retry:'ptp'}));
let peq = {output_bits:32,loudness:false,fine_volume:false,enabled:true,active:false,rate:48000,max_bands:16,grid:[20,100,1000,10000,20000],
  channels:[0,1].map(()=>({preamp_db:0,bands:[],response:[0,0,0,0,0]}))};
(async()=>{
  const browser=await chromium.launch({headless:true});
  try {
    const page=await browser.newPage({viewport:{width:1440,height:900},acceptDownloads:true});
    const errors=[],posts=[],gets=[],remoteCmds=[];
    let failStatus=false,failOta=false,unexpected=[];
    page.on('pageerror',e=>errors.push(e.message));
    page.on('dialog',d=>d.accept());
    await page.routeWebSocket('**/ws/logs',ws=>{ws.send('I (123) audio: ready\n');ws.send('W (124) network: sample\n');});
    await page.route('**/*',async route=>{
      const req=route.request(),url=new URL(req.url()),p=url.pathname;
      if(url.host!=='fable.test'){unexpected.push(req.url());return route.abort();}
      if(req.method()==='POST'){
        const allowed=['/api/wifi/config','/api/device/name','/api/ota/update','/api/led/brightness','/api/audio/channel',
          '/api/audio/dual','/api/pc/config','/api/pc/wake','/api/system/restart','/api/peq','/api/peq/import',
          '/api/logs/level','/api/speedtest/upload','/api/eq','/api/audio/sub','/api/audio/biamp','/api/remote'];
        if(!allowed.includes(p)){unexpected.push(p);return route.abort();}
        posts.push({path:p,body:req.postData()});
        if(p==='/api/ota/update')return route.fulfill({status:failOta?500:200,body:'OTA'});
        if(p==='/api/speedtest/upload')return route.fulfill({body:'ok'});
        if(p==='/api/peq'){
          let body=JSON.parse(req.postData());
          if(body.enabled!==undefined)peq.enabled=body.enabled;
          if(body.channels)peq.channels=[0,1].map((_,i)=>({...body.channels[body.channels.length===1?0:i],response:[0,0,0,0,0]}));
          return route.fulfill({json:{success:true,saved:true}});
        }
        if(p==='/api/peq/import')return route.fulfill({json:{success:true,bands:2,skipped:1}});
        if(p==='/api/pc/wake')return route.fulfill({json:{success:false,detail:'No wake path'}});
        if(p==='/api/remote'){remoteCmds.push(url.searchParams.get('cmd'));return route.fulfill({json:{success:true}});}
        return route.fulfill({json:{success:true}});
      }
      if(req.method()!=='GET'){unexpected.push(req.method()+' '+p);return route.abort();}
      const pages={'/':'index','/peq':'peq','/eq':'eq','/logs':'logs','/speedtest':'speedtest'};
      if(pages[p])return route.fulfill({path:path.join(root,pages[p]+'.html'),contentType:'text/html'});
      gets.push(p);
      if(p==='/api/debug/seek_mode'){
        status.homekit.prefer_verify=url.searchParams.get('verify')==='1';
        return route.fulfill({json:{verify:status.homekit.prefer_verify}});
      }
      if(p==='/api/status' && failStatus)return route.fulfill({status:503,body:'offline'});
      if(p==='/api/now-playing/artwork'){
        const png=Buffer.from('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==','base64');
        return route.fulfill({status:200,contentType:'image/png',body:png});
      }
      if(p==='/api/speedtest/download')return route.fulfill({body:Buffer.alloc(Number(url.searchParams.get('bytes')))});
      if(p==='/api/speedtest/ping')return route.fulfill({body:'pong'});
      const data={
        '/api/status':status,'/api/system/info':info,'/api/peq':peq,
        '/api/dropouts':{boot,capacity:320,uptime_ms:900000,events},
        '/api/tasks':{cpu_sample_valid:true,tasks:[{name:'Audio',cpu_percent:2.6,stack_free:911}]},
        '/api/led/brightness':{success:true,brightness:96},'/api/audio/channel':{success:true,mode:0,locked:false},
        '/api/wifi/scan':{success:true,networks:[{ssid:'<i>example</i>',rssi:-60}]},
        '/api/logs/level':{success:true,tags:[{tag:'*',level:'info'},{tag:'audio',level:'debug'}],journal_bytes:1234,max_compiled:'debug'},
        '/api/eq':{success:true,gains:Array(15).fill(0)},
        '/api/audio/sub':{success:true,available:true,offset:0,min:-15,max:15,crossover:80,xo_min:40,xo_max:400,
          min_db:-15,max_db:15,freqs_low:[40,60],freqs_high:[125,250],gains:{sub:[0,0],sat:[0,0]}},
        '/api/audio/biamp':{success:true,active:true,crossover:2500,xo_min:1500,xo_max:4000,swap:false,
          min_db:-15,max_db:15,freqs_low:[100,200],freqs_high:[5000,10000],
          gains:{l_low:[0,0],l_high:[0,0],r_low:[0,0],r_high:[0,0]}}
      };
      if(!(p in data)){unexpected.push(p);return route.abort();}
      return route.fulfill({json:data[p]});
    });
    const snap=async name=>{
      if(!shotDir)return;
      fs.mkdirSync(shotDir,{recursive:true});
      await page.screenshot({path:path.join(shotDir,'Fable-Zero-'+name+'.png'),animations:'disabled'});
    };
    const fit=async (width,height=844)=>{
      await page.setViewportSize({width,height});
      assert(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth+1),'Horizontal overflow at '+width);
    };
    const go=async name=>{await page.locator('header nav a', {hasText:name}).click();};
    await page.goto('http://fable.test/');
    await page.waitForFunction(()=>document.querySelector('#track').textContent==='Nothing playing');
    await page.locator('#sound-link').waitFor();
    assert.equal(await page.locator('#play-state').innerText(),'Ready');
    assert(!gets.includes('/api/dropouts') && !gets.includes('/api/tasks'));
    await snap('desktop');
    await fit(390);await snap('phone');await fit(320);await fit(1440,900);
    Object.assign(status,{
      output:{source:'airplay',envelope:'open',dma_underruns:0},
      airplay:{connected:true,stream_active:true,paused:false,sender_name:'Phone',volume_db:-27},
      now_playing:{valid:true,title:'Drift',artist:'Mira',album:'Coastlines',duration_s:259,position_s:92,age_s:0,has_artwork:true,artwork_seq:1}
    });
    await page.waitForTimeout(4200);
    assert.equal(await page.locator('#track').innerText(),'Drift');
    assert.equal(await page.locator('#volume').innerText(),'Volume 10%');
    assert.equal(await page.locator('#remote').isHidden(),true);
    status.airplay.remote=true;
    await page.locator('#remote:not([hidden])').waitFor({timeout:6000});
    assert.equal(await page.locator('#remote-pp').getAttribute('aria-label'),'Pause');
    await page.locator('#remote [data-cmd=next]').click();
    await page.locator('#remote-pp:not([disabled])').waitFor();
    await page.locator('#remote-pp').click();
    await page.waitForTimeout(300);
    assert.deepEqual(remoteCmds,['next','playpause']);
    assert.equal(await page.locator('#remote-pp').getAttribute('aria-label'),'Play');
    status.airplay.paused=true;
    await page.waitForTimeout(4200);
    assert.equal(await page.locator('#remote-pp').getAttribute('aria-label'),'Play');
    status.airplay.paused=false;
    await page.locator('#artwork:not([hidden])').waitFor();
    assert.equal(await page.locator('#artwork').getAttribute('src'),'/api/now-playing/artwork?v=1');
    assert.equal(await page.locator('#artwork-fallback').isHidden(),true);
    status.now_playing.artwork_seq=2;
    await page.waitForTimeout(4200);
    assert.equal(await page.locator('#artwork').getAttribute('src'),'/api/now-playing/artwork?v=2');
    status.now_playing.has_artwork=false;
    status.now_playing.artwork_seq=0;
    await page.waitForTimeout(4200);
    assert.equal(await page.locator('#artwork').isHidden(),true);
    assert.equal(await page.locator('#artwork-fallback').isHidden(),false);
    await snap('playing');
    // Keep the cover and transport centred even with a wrapped title.
    const original = status.now_playing;
    const title = 'The Night’s Coming [From GTAVI: Original Score]';
    status.now_playing = {...original,title,album:title+' - Single',artist:'Justice & Djo',has_artwork:true,artwork_seq:3};
    Object.assign(status.airplay,{sid:7,web_controls:true,sender_name:'Edward'});
    await page.evaluate(()=>refreshStatus());
    await page.locator('#artwork:visible').waitFor();
    assert.equal(await page.locator('#artist').innerText(),'Justice & Djo');
    assert.equal(await page.locator('#source-name').innerText(),'Edward');
    assert(await page.locator('#airplay-icon').isVisible());
    assert(!/Bedroom Speakers|Playing/.test(await page.locator('#scene').innerText()));
    for (const width of [320,390,581,768,1440]) {
      await fit(width);
      const rect = selector=>page.locator(selector).boundingBox();
      const [art,copy,player,pause,source,clock,level] = await Promise.all(
        ['.disc','.player-copy','.player','#remote-pp','#sender','#timeline','#scene .level'].map(rect));
      assert(Math.abs(art.y+art.height/2-copy.y-copy.height/2)<1);
      assert(Math.abs(pause.x+pause.width/2-player.x-player.width/2)<1);
      assert(source.x+source.width>player.x+player.width-30 && source.y<clock.y);
      assert(pause.y>=clock.y+clock.height && level.y>clock.y);
      assert(await page.locator('.player').evaluate(e=>e.scrollWidth<=e.clientWidth));
      if(width===390||width===1440)await snap('player-'+width);
    }
    status.now_playing=original;
    await go('Activity');
    await page.locator('.event').first().waitFor();
    await page.locator('.event summary').first().click();
    assert.match(await page.locator('.event').first().innerText(),/AirPlay clock unavailable/);
    await snap('diagnostics');
    await page.locator('#filter').selectOption('retry');
    assert.equal(await page.locator('.event').count(),1);
    await page.locator('#query').fill('clock');
    assert.equal(await page.locator('.event').count(),1);
    const dl=page.waitForEvent('download');await page.locator('#export').click();
    const exported=JSON.parse(fs.readFileSync(await (await dl).path(),'utf8'));
    assert.equal(exported.events.length,1);assert(!('airplay' in exported));
    await page.locator('#tasks summary').click();await page.locator('#cpu table').waitFor();
    assert.match(await page.locator('#cpu').innerText(),/2.6%/);
    await fit(390);await snap('diagnostics-phone');await fit(320);await fit(1440,900);
    assert(await page.evaluate(()=>JSON.parse(localStorage.getItem('fable-events-v1')).length===3));
    boot=1155;events.splice(0);status.timing.dropout_count=0;status.timing.dropout_ms=0;
    await page.waitForTimeout(4200);
    await page.locator('#query').fill('');await page.locator('#filter').selectOption('all');
    assert.match(await page.locator('#events').innerText(),/Saved/);
    await page.locator('#filter').selectOption('now');assert.equal(await page.locator('.event').count(),0);
    await go('Device');await page.locator('#light-form').waitFor();
    await page.locator('#verify').check();
    await page.locator('#verify:enabled').waitFor();
    assert.equal(status.homekit.prefer_verify,true);
    await page.locator('#scan').click();
    await page.getByRole('button',{name:'<i>example</i> · -60 dBm'}).click();
    assert.equal(await page.locator('#ssid').inputValue(),'<i>example</i>');
    await page.locator('#wifi-pass').fill('test-password');
    await page.getByRole('button',{name:'Connect to WiFi'}).click();
    await page.waitForFunction(()=>document.querySelector('#wifi-msg').textContent.includes('saved'));
    assert.equal(JSON.parse(posts.at(-1).body).ssid,'<i>example</i>');
    await page.locator('#device-name').fill('Test Speaker');
    await page.getByRole('button',{name:'Save name'}).click();
    await page.waitForFunction(()=>document.querySelector('#name-msg').textContent.includes('saved'));
    await page.locator('#wake').click();await page.waitForFunction(()=>document.querySelector('#wake-msg').dataset.error==='true');
    await page.locator('#pc-form button').click();
    assert(!('wol_mac' in JSON.parse(posts.at(-1).body)));
    failOta=true;
    await page.locator('#firmware').setInputFiles({name:'test.bin',mimeType:'application/octet-stream',buffer:Buffer.from('test')});
    await page.locator('#ota').click();await page.waitForFunction(()=>document.querySelector('#ota-msg').textContent.includes('could not be confirmed'));
    await fit(320);await fit(1440,900);
    await go('Listen');status.airplay.paused=true;await page.waitForTimeout(4200);
    assert.equal(await page.locator('#play-state').innerText(),'Paused');
    failStatus=true;await page.waitForTimeout(4200);
    assert.equal(await page.locator('#track').innerText(),'Playback unavailable');
    failStatus=false;
    await page.goto('http://fable.test/peq');await page.locator('#bypass:enabled').waitFor();
    for (const key of ['loudness','fine_volume']) {
      await page.locator('#'+key).check();
      await page.locator('#'+key+':enabled').waitFor();
      assert.deepEqual(JSON.parse(posts.at(-1).body),{[key]:true});
    }
    await page.locator('#add').click();await page.locator('#bands input').first().fill('500');
    await page.locator('#filters button.primary').click();
    await page.waitForFunction(()=>document.querySelector('#filter-msg').textContent.includes('saved'));
    assert.equal(peq.channels[0].bands[0].fc,500);
    await page.locator('#right').click();await page.locator('#add').click();await page.locator('#linked').check();
    await page.locator('#filters button.primary').click();
    await page.waitForFunction(()=>document.querySelector('#filter-msg').textContent.includes('saved'));
    assert.equal(peq.channels[0].bands[0].fc,1000);
    await page.locator('#rew').setInputFiles({name:'filters.txt',mimeType:'text/plain',buffer:Buffer.from('Filter 1: ON PK')});
    await page.locator('#import').click();await page.waitForFunction(()=>document.querySelector('#rew-msg').textContent.includes('Imported'));
    await fit(320);await fit(1440,900);
    await page.goto('http://fable.test/logs');await page.locator('#terminal').getByText('ready',{exact:false}).waitFor();
    await page.locator('#log-filter').fill('network');assert.equal(await page.locator('#terminal div:visible').count(),1);
    await page.locator('#pause').click();assert.equal(await page.locator('#pause').innerText(),'Resume');
    await page.locator('#tag').selectOption('audio');await page.locator('#set-level').click();
    await page.waitForFunction(()=>document.querySelector('#log-msg').textContent.includes('updated'));
    await page.goto('http://fable.test/speedtest');
    await page.locator('#download').click();await page.waitForFunction(()=>document.querySelector('#test-record').textContent.includes('Download ·'));
    await page.locator('#upload').click();await page.waitForFunction(()=>document.querySelector('#test-record').textContent.includes('Upload ·'));
    await page.locator('#ping').click();await page.waitForFunction(()=>document.querySelector('#test-record').textContent.includes('Latency test completed'));
    await fit(320);
    info.info.eq_supported=true;info.info.sub_supported=true;
    await page.goto('http://fable.test/eq');await page.locator('#shared:visible').waitFor();await page.locator('#sub:visible').waitFor();
    await page.locator('#preset').selectOption('bass');await page.locator('#shared-apply').click();
    await page.waitForFunction(()=>document.querySelector('#shared-msg').textContent.includes('applied'));
    await fit(320);
    info.info.dual_supported=true;
    await page.goto('http://fable.test/eq');await page.locator('#biamp:visible').waitFor();
    assert(await page.locator('#shared').isHidden());
    assert.deepEqual(errors,[]);assert.deepEqual(unexpected,[]);
    console.log('Passed Fable browser tests for playback, responsive views, diagnostics archive and export, device settings, EQ, logs and network tests.');
  } finally {await browser.close();}
})().catch(e=>{console.error(e);process.exitCode=1;});
