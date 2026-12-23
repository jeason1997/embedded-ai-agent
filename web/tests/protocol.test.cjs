// Exercise the page's pure protocol, scheduling and timing logic without a
// device, a network connection or any generated audio.
const assert = require('node:assert/strict')
const fs = require('node:fs')
const path = require('node:path')
const test = require('node:test')
const vm = require('node:vm')

const page = fs.readFileSync(path.join(__dirname, '../static/index.html'), 'utf8')
const protocol = page.match(/<script id="device-protocol">([\s\S]*?)<\/script>/)[1]
const { encodeCommand, validImageLink, speechSegments, TurnQueue, PcmClock } = vm.runInNewContext(
  protocol + '\n({encodeCommand,validImageLink,speechSegments,TurnQueue,PcmClock})', { TextEncoder, URL }
)

test('the browser scripts parse together', () => {
  const scripts = [...page.matchAll(/<script[^>]*>([\s\S]*?)<\/script>/g)]
  assert.equal(scripts.length, 2)
  new vm.Script(scripts.map(s => s[1]).join('\n'))
})

test('UTF-8 and JSON limits are enforced independently', () => {
  const request = { type: 'text', text: '文'.repeat(600), tts: false }
  assert.deepEqual(JSON.parse(encodeCommand(request)), request)
  for (const text of ['文'.repeat(601), 'a\0b', '\u0001'.repeat(700)]) {
    assert.throws(() => encodeCommand({ ...request, text }))
  }
})

test('image references are HTTPS URLs without embedded credentials', () => {
  assert.ok(validImageLink('https://images.example.org/p.png?x=1'))
  for (const url of [
    'http://images.example.org/p.png', 'data:image/png;base64,AA',
    'https://example.org/space in path', 'https:///not-valid', 'https://user:pass@example.org/',
    'https://example.org/' + '图'.repeat(250)
  ]) assert.ok(!validImageLink(url), url)
})

test('long read-aloud text is sent without truncating multibyte characters', () => {
  const text = ('断句。🍵' + '\u0001'.repeat(700) + '你好'.repeat(350)).repeat(3)
  const parts = [...speechSegments(text)]
  assert.ok(parts.length > 1)
  assert.equal(parts.join(''), text)
  for (const part of parts) {
    const payload = encodeCommand({ type: 'speak', text: part })
    assert.ok(Buffer.byteLength(payload) <= 4096)
    assert.equal(Buffer.from(part).toString(), part)
  }
})

test('auto playback permits input while its stream still owns the socket', () => {
  for (const kind of ['text', 'start']) {
    const turns = new TurnQueue()
    const current = { kind, playback: false }
    turns.add(current)
    assert.equal(turns.inputBusy, true)
    assert.equal(turns.interrupt(), false)
    current.playback = true
    assert.equal(turns.inputBusy, false)
    assert.throws(() => turns.add({ kind: 'text' }))
    assert.equal(turns.interrupt(), true)
    assert.equal(turns.inputBusy, false)
    assert.equal(turns.interrupt(), false)
    assert.equal(turns.active, current)
    assert.equal(turns.idle(), null)
  }
})

test('interrupt drops long read-aloud continuation and only idle releases the queued turn', () => {
  for (const kind of ['text', 'start', 'speak']) {
    const turns = new TurnQueue()
    const original = { kind: 'speak', playback: true, remaining: speechSegments('文'.repeat(1500)) }
    turns.add(original)
    assert.equal(turns.inputBusy, false)
    assert.equal(turns.interrupt(), true)
    const next = { kind, playback: kind === 'speak' }
    turns.add(next)
    assert.equal(turns.active, original)
    assert.equal(turns.active.muted, true)
    assert.equal(turns.active.remaining, null)
    assert.equal(turns.inputBusy, kind !== 'speak')
    assert.throws(() => turns.add({ kind: 'text' }))
    assert.equal(turns.idle(), next)
    assert.equal(turns.active.muted, undefined)
    assert.equal(turns.queued, null)
  }
})

test('PCM playout follows sample duration across uneven arrival times', () => {
  const clock = new PcmClock()
  let at = clock.schedule(1, 480, 12000)
  assert.ok(at > 1 && at < 1.5)
  at += 480 / 12000
  for (const arrival of [1.14, 1.15, 1.21, 1.31, 1.42]) {
    assert.ok(Math.abs(clock.schedule(arrival, 1920, 24000) - at) < 1e-8)
    at += 1920 / 24000
  }
  assert.equal(clock.misses, 0)
  assert.ok(clock.schedule(3, 480, 12000) > 3.22)
  assert.equal(clock.misses, 1)
})

test('40 ms packets and a short final block play without padding or clock drift', () => {
  const clock = new PcmClock()
  const start = clock.schedule(0, 480, 12000)
  for (let n = 1; n < 200; ++n) {
    // Bursts of PCM delivered by the network, with up to 320 ms jitter.
    const at = clock.schedule(n * 0.04 + (8 - (n % 9)) * 0.04, 480, 12000)
    assert.ok(Math.abs(at - (start + n * 0.04)) < 1e-8)
  }
  clock.schedule(8, 162, 12000)
  assert.equal(clock.misses, 0)
  assert.ok(Math.abs(clock.until - (start + 8 + 162 / 12000)) < 1e-8)
})

test('real samples gate startup, slow links and underrun recovery', () => {
  const clock = new PcmClock()
  assert.equal(clock.needsBuffer(0, 0.04), true)
  assert.equal(clock.needsBuffer(0.15, 0.24), false)
  clock.schedule(0.15, 2880, 12000)
  assert.equal(clock.needsBuffer(0.42, 0.04), false)
  assert.equal(clock.needsBuffer(2, 0.04), true)
  assert.equal(clock.needsBuffer(3, 1.2), false)
  const slow = new PcmClock()
  assert.equal(slow.needsBuffer(3, 0.04), true)
  assert.equal(slow.needsBuffer(3.7, 0.24), true)
  assert.equal(slow.needsBuffer(5, 1.2), false)
})
