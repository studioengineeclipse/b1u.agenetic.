// Browser test of the B1U live studio (the JavaScript in src/serve/studio_html.c), driven
// through a real headless Chromium against a running `b1u serve`.
//   node tests/js/studio.test.js http://127.0.0.1:PORT
// Each feature must produce its effect, and the page must raise no errors.
'use strict';
const { chromium } = require('playwright');

const base = process.argv[2];
let pass = 0, fail = 0;
function check(cond, what) {
  if (cond) { pass++; console.log('  ok   ' + what); } else { fail++; console.log('  FAIL ' + what); }
}

async function imageLoaded(page, timeout) {
  return page.waitForFunction(() => {
    const i = document.querySelector('#stage img');
    return i && i.complete && i.naturalWidth > 0;
  }, null, { timeout }).then(() => true, () => false);
}

(async () => {
  const browser = await chromium.launch();
  const page = await browser.newPage();
  const errors = [];
  page.on('pageerror', e => errors.push('pageerror: ' + e.message));
  page.on('console', m => { if (m.type() === 'error') errors.push('console: ' + m.text()); });
  try {
    await page.goto(base + '/', { waitUntil: 'load' });
    check(await page.title() !== '' && await page.locator('#prompt').count() === 1, 'studio page loads with its controls');
    check(await page.locator('#chips .chip').count() >= 5, 'example prompts are built by the script');

    // a still: the image arrives and the status reports the time
    await page.fill('#prompt', 'a forest path with stone ruins');
    await page.selectOption('#size', { index: 0 }).catch(() => {});
    await page.click('#still');
    check(await imageLoaded(page, 60000), 'still: the rendered PNG loads into the stage');
    check(await page.waitForFunction(() => /still rendered in \d+ ms/.test(document.querySelector('#status').textContent), null,
      { timeout: 60000 }).then(() => true, () => false), 'still: status reports the render time');

    // the scene IR and the atom assembly come back as text
    await page.click('#scene');
    check(await page.waitForFunction(() => document.querySelector('#out').textContent.length > 50, null, { timeout: 30000 })
      .then(() => true, () => false), 'scene IR is fetched and shown');
    await page.click('#asm');
    check(await page.waitForFunction(() => /barrier|halt|ldp|stp/i.test(document.querySelector('#out').textContent), null,
      { timeout: 30000 }).then(() => true, () => false), 'atom assembly is fetched and shown');

    // a quantum circuit runs on the fabric
    await page.click('#qgrover');
    check(await page.waitForFunction(() => /19|10011/.test(document.querySelector('#out').textContent), null, { timeout: 30000 })
      .then(() => true, () => false), 'Grover search circuit returns its result');

    // live: the MJPEG stream starts producing frames, and stop clears it
    await page.click('#live');
    check(await imageLoaded(page, 60000), 'live: MJPEG frames arrive in the stage');
    await page.click('#stop');
    check(await page.locator('#stage .ph').count() === 1, 'stop clears the stage');

    check(errors.length === 0, 'no page or console errors' + (errors.length ? ': ' + errors.join(' | ') : ''));
  } catch (e) {
    fail++;
    console.log('  FAIL studio test aborted: ' + e.message);
  } finally {
    await browser.close();
  }
  console.log(`\nstudio: ${pass} passed, ${fail} failed`);
  process.exit(fail ? 1 : 0);
})();
