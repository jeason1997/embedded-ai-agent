// Run the actual command encoder alone. There is no device, network or DOM in this test.
const assert = require('node:assert/strict')
const fs = require('node:fs')
const path = require('node:path')
const test = require('node:test')
const vm = require('node:vm')

const page = fs.readFileSync(path.join(__dirname, '../static/index.html'), 'utf8')
const protocol = page.match(/<script id="device-protocol">([\s\S]*?)<\/script>/)[1]
const { encodeCommand, validImageLink, speechSegments } = vm.runInNewContext(
  protocol + '\n({encodeCommand,validImageLink,speechSegments})', { TextEncoder, URL }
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
