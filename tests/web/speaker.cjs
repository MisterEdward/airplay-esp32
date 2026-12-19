// SPDX-License-Identifier: GPL-3.0-or-later
// Run with Node and Playwright Chromium installed. All speaker requests are mocked.
const fs = require('fs'),
  { chromium } = require('playwright'),
  assert = require('node:assert/strict');
const root = require('path').resolve(__dirname, '../../data/www') + '/';
const sample = {
  success: true,
  output: { source: 'idle', envelope: 'silent', dma_underruns: 0 },
  pc: { available: true, streaming: false, pc_state: 'asleep', feedback_mode: 'auto', ring_ms: 0 },
  now_playing: { valid: false },
  arbiter: { airplay_playing: false },
  airplay: { connected: false },
  timing: {
    state: 'WAIT_ANCHOR',
    wait: 'Clock',
    buffered_blocks: 44,
    err_us: 14,
    packets_dropped: 0,
    dropout_count: 3,
    dropout_ms: 3956,
    resumed: 2,
    recovery_requests: 1,
    trace_lost: 0,
  },
  ptp: { locked: false, rejoins: 1 },
  firmware: { commit: 'local', uptime_s: 900 },
};
const info = {
  success: true,
  info: { wifi_connected: true, device_name: 'Studio Speaker', ip: '192.0.2.1', free_heap: 250000 },
};
let boot = 1122;
const events = [
  ['ptp_wait', 3872],
  ['tcp', 76],
  ['underrun', 8],
].map(([cause, duration_ms], i) => ({
  id: 3 - i,
  start_ms: 880000 - i * 145321,
  cause,
  duration_ms,
  ongoing: false,
  resumed: i < 2,
  sid: 30 - i,
  epoch: 3,
  blocks: 4,
  packet_ms: 15,
  ptp_ms: 3210,
  decode_ms: 12,
  transport: 'TCP',
  attempts: i === 0 ? 1 : 0,
  retry: 'ptp',
}));
(async () => {
  const browser = await chromium.launch({ headless: true });
  try {
    const page = await browser.newPage({ viewport: { width: 1280, height: 800 } });
    let errors = [],
      requests = [],
      fail = false,
      posts = [],
      otaFail = false;
    page.on('dialog', d => d.accept());
    page.on('pageerror', (err) => {
      errors.push(err.message);
      console.error(err.message);
    });
    await page.route('**/*', (route) => {
      const req = route.request(),
        url = new URL(req.url()),
        p = url.pathname;
      if (url.host !== 'fable.test') {
        errors.push(p);
        return route.abort();
      }
      if (req.method() === 'POST') {
        if (!['/api/wifi/config','/api/device/name','/api/ota/update'].includes(p)) {
          errors.push('Unexpected POST ' + p);
          return route.abort();
        }
        posts.push({path:p,body:req.postData()});
        if (p === '/api/ota/update') return route.fulfill({status:otaFail?500:200,body:'OTA response'});
        return route.fulfill({json:{success:true}});
      }
      if (req.method() !== 'GET') { errors.push(p); return route.abort(); }
      requests.push(p);
      if (p === '/') return route.fulfill({ path: root + 'index.html', contentType: 'text/html' });
      if (fail) return route.fulfill({ status: 503, body: 'Unavailable' });
      const data = {
        '/api/status': sample,
        '/api/system/info': info,
        '/api/peq': { enabled: true, active: false },
        '/api/audio/channel': { success: true, mode: 0 },
        '/api/led/brightness': { success: true, brightness: 96 },
        '/api/dropouts': { boot, capacity: 320, total: events.length, uptime_ms: 900000, events },
        '/api/tasks': { tasks: [{ name: 'Audio', cpu_percent: 2.6, stack_free: 911 }] },
        '/api/wifi/scan': { success: true, networks: [{ ssid: '<i>example</i>', rssi: -60 }] },
      };
      return route.fulfill({ json: data[p] || {} });
    });
    const snap = async (name) => {
      await page.waitForTimeout(140);
      if (process.env.FABLE_SCREENSHOTS)
        await page.screenshot({
          path: require('path').join(process.env.FABLE_SCREENSHOTS, name + '.png'),
        });
    };
    const fit = async (w, h = 844) => {
      await page.setViewportSize({ width: w, height: h });
      await page.waitForTimeout(70);
      let diff = await page.evaluate(() => document.documentElement.scrollWidth - innerWidth);
      assert(diff <= 1, 'Horizontal overflow ' + diff + ' at ' + w);
    };
    const go = async (s) => {
      await page.locator('header a[href="#' + s + '"]').click();
      await page.locator('#' + s).waitFor({ state: 'visible' });
    };
    await page.goto('http://fable.test/');
    await page.waitForTimeout(350);
    await snap('idle');
    assert(!requests.includes('/api/dropouts'));
    assert(!requests.includes('/api/tasks'));
    assert.equal(await page.locator('#listen-state').innerText(), 'Ready');
    sample.output.source = 'usb';
    sample.pc.pc_state = 'off';
    await page.evaluate(() => loadStatus());
    assert.equal(await page.locator('#listen-state').innerText(), 'Ready');
    assert.equal(await page.locator('#listen-volume').innerText(), '—');
    await fit(390);
    await snap('phone');
    await fit(320);
    await fit(1280, 800);
    Object.assign(sample, {
      airplay: { connected: true, sender_name: 'iPhone', volume_db: -27, paused: false },
      output: { source: 'airplay', envelope: 'open', dma_underruns: 0 },
      now_playing: {
        valid: true,
        title: 'Drift',
        album: 'Coastlines',
        artist: 'Mira',
        duration_s: 259,
        position_s: 92,
      },
      arbiter: { airplay_playing: true },
    });
    await page.evaluate(() => loadStatus());
    await snap('play');
    assert.equal(await page.locator('#listen-volume').innerText(), '10%');
    await go('diagnostics');
    await page.waitForSelector('.incident', { timeout: 2600 });
    await page.locator('.incident').first().click();
    await snap('diag');
    await page.locator('#filter').selectOption('retry');
    assert.equal(await page.locator('.incident').count(), 1);
    let dl = page.waitForEvent('download');
    await page.click('#export');
    const file = await dl;
    const json = JSON.parse(fs.readFileSync(await file.path()));
    assert.equal(json.events.length, 1);
    assert(!('airplay' in json));
    await page.click('#tasks summary');
    await page.waitForSelector('#cpu>div', { timeout: 2600 });
    await fit(320);
    await fit(390);
    await snap('diag-mobile');
    boot = 1155;
    events.splice(0);
    sample.timing.dropout_count = 0;
    sample.timing.dropout_ms = 0;
    await page.evaluate(() => loadStatus());
    await page.waitForTimeout(350);
    assert((await page.locator('#events').innerText()).includes('Saved'));
    await page.locator('#filter').selectOption('now');
    assert.equal(await page.locator('.incident').count(), 0);
    await go('settings');
    await fit(320);
    await fit(1280, 850);
    await snap('settings');
    await page.click('[onclick="scanWiFi()"]');
    await page.waitForSelector('.wifi-item');
    assert.equal(await page.locator('.ssid').innerText(), '<i>example</i>');
    await page.locator('.wifi-item').click();
    assert.equal(await page.locator('#wifi-ssid').inputValue(), '<i>example</i>');
    await page.locator('#wifi-pass').fill('test-password');
    await page.getByRole('button',{name:'Connect to WiFi'}).click();
    await page.waitForFunction(()=>document.querySelector('#wifi-msg').textContent.includes('Saved'));
    assert.equal(JSON.parse(posts.at(-1).body).ssid,'<i>example</i>');
    await page.locator('#dev-name').fill('Test Speaker');
    await page.getByRole('button',{name:'Save Name'}).click();
    await page.waitForFunction(()=>document.querySelector('#name-msg').textContent.includes('Saved'));
    assert.equal(JSON.parse(posts.at(-1).body).name,'Test Speaker');
    otaFail=true;
    await page.locator('#fw-file').setInputFiles({name:'test.bin',mimeType:'application/octet-stream',buffer:Buffer.from('test')});
    await page.locator('#ota-btn').click();
    await page.waitForFunction(()=>document.querySelector('#ota-msg').textContent.includes('could not be confirmed'));
    assert(await page.locator('#ota-btn').isEnabled());
    await go('listen');
    sample.airplay.paused = true;
    await page.evaluate(() => loadStatus());
    assert.equal(await page.locator('#listen-state').innerText(), 'Paused');
    info.info.device_name = 'Living Room Speakers Rear Left Channel';
    sample.now_playing.title = 'ABC'.repeat(60);
    await page.evaluate(() => Promise.all([loadInfo(), loadStatus()]));
    await fit(320);
    await fit(820);
    sample.output.source = 'usb';
    sample.pc.streaming = true;
    sample.pc.muted = true;
    await page.evaluate(() => loadStatus());
    assert.equal(await page.locator('#listen-volume').innerText(), '0%');
    fail = true;
    await page.evaluate(() => loadStatus());
    assert.equal(await page.locator('#listen-state').innerText(), 'Offline');
    assert.equal(await page.locator('#np-title').innerText(), 'Playback unavailable');
    assert.deepEqual(errors, []);
    console.log(
      'Passed UI navigation, mobile, playback, Wi-Fi, task list, history, archive and export.',
    );
  } finally {
    await browser.close();
  }
})().catch((err) => {
  console.error(err);
  process.exitCode = 1;
});
