// Exercise the page's pure protocol, scheduling and timing logic without a
// device, a network connection or any generated audio.
const assert = require('node:assert/strict')
const fs = require('node:fs')
const path = require('node:path')
const test = require('node:test')
const vm = require('node:vm')

const page = fs.readFileSync(path.join(__dirname, '../static/index.html'), 'utf8')
const protocol = page.match(/<script id="device-protocol">([\s\S]*?)<\/script>/)[1]
const { encodeCommand, validImageLink, speechCommands, replayCommands, confirmReply, TurnQueue, PcmClock } = vm.runInNewContext(
  protocol + '\n({encodeCommand,validImageLink,speechCommands,replayCommands,confirmReply,TurnQueue,PcmClock})', { TextEncoder, URL }
)

test('the browser scripts parse together', () => {
  const scripts = [...page.matchAll(/<script[^>]*>([\s\S]*?)<\/script>/g)]
  assert.equal(scripts.length, 4)
  new vm.Script(scripts.map(s => {
    const src = s[0].match(/^<script src="\/static\/([\w-]+\.js)"/)
    return src ? fs.readFileSync(path.join(__dirname, '../static', src[1]), 'utf8') : s[1]
  }).join('\n'))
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
  const parts = [...speechCommands(text)]
  assert.ok(parts.length > 1)
  assert.equal(parts.map(part => part.text).join(''), text)
  for (const part of parts) {
    const payload = encodeCommand(part)
    assert.ok(Buffer.byteLength(payload) <= 4096)
    assert.equal(Buffer.from(part.text).toString(), part.text)
  }
})

test('single manual reading preserves the original speak command', () => {
  const text = '正文和 `code`'
  const commands = [...speechCommands(text)].map(c => JSON.parse(encodeCommand(c)))
  assert.deepEqual(commands, [{ type: 'speak', text }])
  assert.equal([...speechCommands('')].length, 0)
})

test('ID-capable playback sends one reference, without text or a retry', () => {
  const info = { provider: 'service_a', speech_by_id: true }
  const message_id = '91827364554637281900'
  for (const extra of [{}, { question_id: '' }, { question_id: '0012345' }]) {
    const speech_ref = { conversation_id: 'c1', message_id, ...extra }
    const commands = replayCommands({ content: '文'.repeat(2000), speech_ref }, 'service_a', 'c1', info)
    assert.deepEqual(JSON.parse(encodeCommand(commands.next().value)), { type: 'speak', speech_ref })
    assert.equal(commands.next().done, true)
  }
})

test('pending answers and bad IDs cannot fall back to the body of the response', () => {
  const info = { provider: 'service_b', speech_by_id: true }
  const speech_ref = { conversation_id: 'c2', message_id: 'm2' }
  for (const msg of [
    { pending: true }, { pending: true, speech_ref },
    { speech_ref: { ...speech_ref, conversation_id: 'wrong' } },
    { speech_ref: { ...speech_ref, message_id: '' } },
    { speech_ref: { ...speech_ref, message_id: 123 } },
    { speech_ref: { ...speech_ref, question_id: 456 } }
  ]) {
    assert.throws(() => replayCommands({ content: '原文', ...msg }, 'service_b', 'c2', info).next())
  }
  assert.throws(() => replayCommands({ content: '原文', speech_ref }, 'other', 'c2', info).next())
})

test('legacy history and services without ID playback still support segmented speech', () => {
  const content = '文'.repeat(750)
  const speech_ref = { conversation_id: 'c3', message_id: 'm3' }
  for (const [msg, info] of [
    [{ content }, { provider: 'service_a', speech_by_id: true }],
    [{ content, speech_ref }, { provider: 'service_a', speech_by_id: false }],
    [{ content, speech_ref }, { provider: 'service_a' }]
  ]) {
    assert.deepEqual([...replayCommands(msg, 'service_a', 'c3', info)], [...speechCommands(content)])
  }
})

test('multi-frame readings preserve all Markdown and identify first, middle and last frames', () => {
  const body = 'x'.repeat(5400)
  for (const text of [
    '前文\n```c\n' + body + '\n```\n后文',
    '前文 `' + body + '` 后文',
    '前文 [链接](https://example.org/' + body + ') 后文'
  ]) {
    const commands = [...speechCommands(text)].map(c => JSON.parse(encodeCommand(c)))
    assert.ok(commands.length >= 3)
    assert.equal(commands.map(c => c.text).join(''), text)
    commands.forEach((c, index) => {
      assert.equal(c.type, 'speak')
      assert.equal(c.continuation, index > 0)
      assert.equal(c.more, index < commands.length - 1)
    })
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
    const original = { kind: 'speak', playback: true, remaining: speechCommands('文'.repeat(1500)) }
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

test('navigation releases the view during playback and keeps pending input in its room', () => {
  // Isolate the page's navigation callbacks. No socket, device or media API.
  const navigation = page.slice(page.indexOf('function beginNavigation()'),
    page.indexOf('async function selectConversation('))
  for (const kind of ['start', 'text', 'speak']) {
    const turns = new TurnQueue()
    const owner = { kind, playback: true }
    turns.add(owner)
    const cancelled = []
    const ui = vm.runInNewContext(navigation + `
      let navigation=0,loadingOlder=true,activeTurn={renderFrame:42}
      const interruptPlayback=()=>turns.interrupt()
      const phase=()=>{},notice=()=>{}
      ;({beginNavigation,detachReply,view:()=>activeTurn,loading:()=>loadingOlder})
    `, { turns, cancelAnimationFrame: id => cancelled.push(id) })
    assert.equal(ui.beginNavigation(), 1)
    assert.equal(ui.loading(), false)
    ui.detachReply()
    assert.deepEqual(cancelled, [42])
    assert.equal(ui.view(), null)
    assert.equal(owner.muted, true)
    assert.equal(owner.detached, true)
    assert.equal(turns.active, owner)
    assert.equal(ui.beginNavigation(), 2)
    turns.add({ kind: 'start', pendingPermission: true })
    assert.equal(ui.beginNavigation(), 0)
    assert.equal(turns.idle().kind, 'start')
    assert.equal(ui.beginNavigation(), 0)
  }
})

test('a late assistant event confirms only the interrupted request before idle', () => {
  for (const kind of ['start', 'text']) {
    const turns = new TurnQueue()
    const owner = {
      kind, command: { conversation_id: 'original' }, playback: true,
      answer: { content: '已收到的回复', pending: true }
    }
    turns.add(owner)
    assert.equal(turns.interrupt(), true)
    owner.detached = true
    const next = { kind: 'text', command: { conversation_id: 'other' } }
    turns.add(next)
    const speech_ref = { conversation_id: 'original', message_id: 'm1' }
    assert.equal(confirmReply(owner, { speech_ref }), true)
    assert.equal(confirmReply(owner, { conversation_id: 'other' }), false)
    assert.equal(owner.cid, 'original')
    assert.equal(owner.answer.pending, undefined)
    assert.equal(owner.answer.speech_ref.message_id, 'm1')
    assert.equal(turns.active, owner)
    assert.equal(turns.idle(), next)
    assert.equal(next.command.conversation_id, 'other')
    assert.equal(next.confirmed, undefined)
  }
})

test('detached replies validate their own IDs and never confirm a manual replay', () => {
  const owner = { command: { conversation_id: 'first' }, answer: { pending: true }, detached: true }
  assert.throws(() => confirmReply(owner, {
    conversation_id: 'first', speech_ref: { conversation_id: 'second', message_id: 'm' }
  }))
  assert.equal(owner.answer.pending, true)
  assert.equal(confirmReply(owner, {}), true)
  assert.equal(owner.cid, 'first')
  assert.equal(confirmReply({ kind: 'speak' }, { conversation_id: 'first' }), false)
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

test('24 kHz device audio keeps 20 ms blocks and a final partial block contiguous', () => {
  const clock = new PcmClock()
  const rate = 24000
  const start = clock.schedule(0, 480, rate)
  for (let i = 1; i < 1400; ++i) {
    // Receive up to 150 ms of packets in a burst.
    const arrival = 0.15 * Math.ceil((i * 0.02) / 0.15)
    const at = clock.schedule(arrival, 480, rate)
    assert.ok(Math.abs(at - start - i * 0.02) < 1e-8)
  }
  clock.schedule(28, 168, rate)
  assert.ok(Math.abs(clock.until - start - 28.007) < 1e-8)
  assert.equal(clock.misses, 0)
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

test('a buffered Opus burst starts promptly, retaining normal recovery after a gap', () => {
  const fast = new PcmClock()
  assert.equal(fast.needsBuffer(1, 0.02), true)
  assert.equal(fast.needsBuffer(1.02, 0.25), false)
  const at = fast.schedule(1.02, 12000, 48000, true)
  assert.ok(at > 1.02 && at < 1.12)
  assert.ok(fast.schedule(2, 57600, 48000, true) >= 2.42)
  const slow = new PcmClock()
  slow.needsBuffer(0, 0.02)
  assert.equal(slow.needsBuffer(0.6, 0.25), true)
  assert.ok(slow.schedule(1.8, 57600, 48000, true) >= 2.2)
})
