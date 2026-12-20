const assert = require('node:assert/strict');
const fs = require('node:fs');
const browserType = require('playwright')[process.env.FABLE_BROWSER || 'chromium'];
const path = require('node:path');
(async()=>{
 const browser=await browserType.launch({headless:true});
 try {
 const page=await browser.newPage({viewport:{width:390,height:844},reducedMotion:'reduce'});
 const root=process.env.FABLE_INDEX || path.resolve(__dirname,'../../data/www/index.html');
 let status={success:true,output:{source:'airplay'},airplay:{sid:4,web_controls:true,volume_db:-22,connected:true,stream_active:true,paused:false,remote:true},now_playing:{valid:true,title:'The Long Way Home',artist:'Mira',album:'Coastlines',duration_s:183,position_s:3,playhead_s:15.05}};
 const np=status.now_playing;
 let errors=[],requests=[],controls=[],reject=false;
 let blocked, runningSince;
 page.on('pageerror',e=>errors.push(e.message));
 page.setDefaultTimeout(5000);
 const sync=['[00:00.00]We left the harbour','[00:04.25]Under a setting sun','[00:07.00]The streets are turning gold','[00:11.00]The water mirrors the sky','[00:15.00]Take the long way home','[00:18.70]Past the lights along the pier','[00:23.15]Hold the evening close','[00:28.00]While the tide is still here','[00:32.50][00:41.200]One more mile','[00:36.00]<b>Somewhere</b>'].join('\n');
 await page.route('**/*',async r=>{
  const u=new URL(r.request().url()),p=u.pathname;
  if(u.host==='lrclib.net'){
    requests.push(u);
    assert.equal(r.request().headers().referer,undefined);
    let obj={trackName:u.searchParams.get('track_name'),artistName:np.artist,albumName:np.album,duration:183,syncedLyrics:sync};
    const headers={'access-control-allow-origin':'*'};
    if(obj.trackName==='Slow') await new Promise(resolve=>blocked=resolve);
    if(obj.trackName==='Instrumental')obj.instrumental=true;
    if(obj.trackName==='Plain') obj={...obj,plainLyrics:'Hello\n<em>world</em>',syncedLyrics:null};
    if(obj.trackName==='Missing'||obj.trackName==='Search') {
      if(p==='/api/get')return r.fulfill({status:404,headers,json:{}});
      obj=obj.trackName==='Missing'?[{...obj,duration:210}]:[{...obj,artistName:'Wrong'},obj];
    }
    if(obj.trackName==='Offline')return r.abort();
    return r.fulfill({json:obj,headers}).catch(()=>{});
  }
  if(u.host!=='fable.test') {errors.push(u.host);return r.abort();}
  if(p==='/')return r.fulfill({path:root,contentType:'text/html'});
  if(p==='/api/status'){
    // Keep repeated polls advancing during the simulated playing interval.
    if(runningSince)np.playhead_s=3.98+(Date.now()-runningSince)/1000;
    return r.fulfill({json:status});
  }
  if(p==='/api/system/info')return r.fulfill({json:{success:true,info:{device_name:'Bedroom Speakers',wifi_connected:true}}});
  if(p==='/api/remote'){
    const cmd=u.searchParams.get('cmd'),body=r.request().postDataJSON();
    controls.push({cmd,...body});
    if(reject)return r.fulfill({json:{success:false}});
    if(cmd==='volume')status.airplay.volume_db=(body.value-100)*.3;
    if(cmd==='seek')np.playhead_s=body.value;
    return r.fulfill({json:{success:true}});
  }
  return r.fulfill({json:{}});
 });
 await page.goto('http://fable.test/');
 const q=s=>page.locator(s), current=q('#lyr-lines [aria-current]');
 const refresh=async()=>{await page.evaluate(()=>refreshStatus());};
 const track=async t=>{np.title=t;await refresh()};
 const snap=async n=>{if(process.env.FABLE_SCREENSHOTS)await page.screenshot({path:path.join(process.env.FABLE_SCREENSHOTS,n+'.png')});};
 await q('#open-lyrics').waitFor();
 await page.waitForTimeout(470);assert.equal(requests.length,0);await snap('card');
 await q('#open-lyrics').click();
 await current.waitFor();assert.equal(await current.innerText(),'Take the long way home');
 assert.equal(requests.length,1);assert.equal(requests[0].searchParams.get('album_name'),np.album);
 const blur=()=>q('#lyr-lines p').evaluateAll(rows=>rows.map(row=>{
   const value=getComputedStyle(row).filter;
   return value==='none' ? 0 : parseFloat(value.slice(5));
 }));
 await page.waitForTimeout(80);
 const softness=await blur();
 assert.equal(softness[4],0);
 assert(softness[5]>0 && softness[5]<1 && softness[5]*2.7<softness[6] && softness[6]<softness[7]);
 assert(Math.abs(softness[3]-softness[5])<.01);
 await snap('phone');
 assert.equal(await current.evaluate(e=>e.getAnimations().length),0);
 assert.equal(await q('#lyrics .level input').inputValue(),'27');
 for(const [width,height] of [[320,568],[844,390],[1290,870]]) {
  await page.setViewportSize({width,height});await page.waitForTimeout(100);
  assert(await q('#lyrics').evaluate(e=>e.scrollWidth<=e.clientWidth+1&&e.scrollHeight<=e.clientHeight+1));
  if(width>900)await snap('desk');
 }
 status.airplay.paused=true;np.playhead_s=18.45;await refresh();
 await page.waitForTimeout(530);assert.equal(await current.innerText(),'Take the long way home');
 await q('#lyr-plus').click();assert.match(await current.innerText(),/Past the/);
 await q('#lyr-offset').click();assert.equal(await current.innerText(),'Take the long way home');
 np.playhead_s=41.4;await refresh();assert.equal(await current.innerText(),'One more mile');
 assert.equal(await q('#lyr-lines b').count(),0);
 await q('#lyr-lines').dispatchEvent('wheel');
 await page.waitForTimeout(50);
 assert((await blur()).every(v=>v===0));
 await q('#lyr-follow').click();
 runningSince=Date.now();status.airplay.paused=false;await refresh();await page.waitForFunction(()=>document.querySelector("#lyr-lines [aria-current]")?.textContent.includes("Under a setting sun"));
 assert.match(await current.innerText(),/Under a setting sun/);
 runningSince=null;
 await q('#lyr-close').click(); await page.waitForTimeout(70);
 await q('#open-lyrics').click();await current.waitFor();assert.equal(requests.length,1);
 await track('Slow');for(let i=0;i<30 && !blocked;i++)await page.waitForTimeout(50);assert(blocked);
 await track('Plain');blocked();await q('#lyr-lines p').first().waitFor();
 assert.equal(await q('#lyr-mode').innerText(),'Full lyrics');
 assert((await blur()).every(v=>v===0));
 assert.equal(await q('#lyr-lines button').count(),0);
 assert.equal(await q('#lyr-lines em').count(),0);assert.equal(await q('#lyr-sync').isHidden(),true);
 await track('Instrumental');await page.getByText('Instrumental track').waitFor();
 await track('Search');await current.waitFor();
 await track('Missing');await page.getByText('No lyrics found for this version.').waitFor();
 await track('Offline');await q('#lyr-retry').waitFor();
 assert.match(await q('#lyr-message').innerText(),/reach LRCLIB/);
 await page.keyboard.press('Escape');await q('#lyrics').waitFor({state:'hidden'});
 const count=requests.length;await track('Private');await page.waitForTimeout(400);
 assert.equal(requests.length,count);assert.equal(controls.length,0);
 await page.setViewportSize({width:390,height:844});
 await page.emulateMedia({reducedMotion:'no-preference'});
 const volume=q('#scene .level input');
 await volume.press('ArrowLeft');
 await page.waitForFunction(()=>document.querySelector('#scene output').textContent==='26%');
 await page.waitForTimeout(300);
 assert.deepEqual(controls[0],{cmd:'volume',sid:4,value:26});
 status.airplay.paused=true;np.playhead_s=15.1;
 await refresh();await q('#open-lyrics').click();await current.waitFor();
 assert.equal(await q('#lyrics .level input').inputValue(),'26');
 await q('#lyr-plus').click();
 await q('#lyr-lines button').nth(5).click();
 await page.waitForFunction(()=>document.querySelector('#lyr-lines [aria-current]')?.textContent.includes('Past the'));
 assert.deepEqual(controls[1],{cmd:'seek',sid:4,value:18.2,title:'Private',artist:'Mira',album:'Coastlines'});
 np.playhead_s=23.3;await refresh();
 await page.waitForFunction(()=>document.querySelector('#lyr-lines [aria-current]')?.getAnimations().some(a=>a.effect.getKeyframes().some(k=>k.translate)));
 await page.waitForTimeout(600);
 // Move before the timestamp, but keep the reported lyric and seek time exact.
 await q('#lyr-offset').click();
 const list=q('#lyr-lines');
 const anchor=()=>current.evaluate(e=>{
   const box=e.parentElement;
   return (e.getBoundingClientRect().top-box.getBoundingClientRect().top)/box.clientHeight;
 });
 const start=await anchor();
 assert(start>=0 && start<.12);
 status.airplay.paused=false;
 np.playhead_s=27.35;
 await refresh();
 await q('#lyr-lines.rolling').waitFor();
 const wave=await list.evaluate(e=>{
   const row=e.querySelector('[aria-current]');
   const timing=r=>r.getAnimations().find(a=>a.effect.getKeyframes().some(k=>k.translate))?.effect.getTiming();
   return [row,row.nextElementSibling,row.nextElementSibling.nextElementSibling].map(timing);
 });
 assert(wave.every(t=>t && t.duration>300 && t.duration<=501));
 assert.equal(wave[0].delay,0);
 assert(wave[1].delay>0 && wave[1].delay<=21);
 assert(Math.abs(wave[2].delay-2*wave[1].delay)<1);
 status.airplay.paused=true;np.playhead_s=27.75;await refresh();
 await page.waitForTimeout(580);
 assert.match(await current.textContent(),/Hold the evening/);
 assert(Math.abs(await anchor()-start)<.01);
 assert.equal(await q('#lyr-lines.rolling').count(),0);
 status.airplay.paused=false;np.playhead_s=27.4;await refresh();
 await q('#lyr-lines.rolling').waitFor();
 await list.dispatchEvent('wheel');
 assert.equal(await q('#lyr-lines.rolling').count(),0);
 status.airplay.paused=true;np.playhead_s=28.2;await refresh();
 await q('#lyr-follow').click();
 await page.waitForTimeout(570);
 assert.match(await current.textContent(),/While the tide/);
 assert(Math.abs(await anchor()-start)<.01);
 np.playhead_s=23.3;await refresh();
 await q('#lyr-plus').click();
 await page.waitForTimeout(600);
 const chord=q('#lyr-lines button').nth(4);
 reject=true;
 await chord.focus();await chord.press('Enter');
 await q('#lyr-feedback').getByText(/Couldn/).waitFor();
 assert.equal(controls[2].value,14.5);
 assert.match(await current.textContent(),/Hold the evening/);
 status.airplay.remote=false;await refresh();
 assert(await chord.isDisabled());
 const level=q('#lyrics .level input');
 await level.dispatchEvent('pointerdown');await level.dispatchEvent('input');
 status.airplay.sid=5;await refresh();await level.dispatchEvent('change');
 assert.equal(controls.length,3);
 status.output.source='usb';await refresh();
 assert(await level.isHidden());
 assert.equal(await q('#lyr-lines button').count(),0);
 assert.deepEqual(errors,[]);
 console.log('PASS: mirrored volume, timed seek, stagger, keyboard, refusal, handover and USB');
 console.log('PASS: opt-in, timing, forward/back, pause, offset, follow, repeat stamps, artwork-independent display, stale requests, search, plain, instrumental, mismatch, offline, close, responsive layouts');
 } finally {await browser.close()}
})().catch(e=>{console.error(e);process.exitCode=1});
