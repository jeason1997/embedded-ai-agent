const assert = require('node:assert/strict')
const fs = require('node:fs')
const path = require('node:path')
const test = require('node:test')
const vm = require('node:vm')

const source = fs.readFileSync(path.join(__dirname, '../static/ogg-opus.js'), 'utf8')
const Demuxer = vm.runInNewContext(source + '\nOggOpusDemuxer')
const tags = Buffer.from('OpusTags\0\0\0\0\0\0\0\0')
const frame = Buffer.from([0xf8, 0xff, 0xfe]) // 20 ms Opus silence

function head(skip = 312) {
  const bytes = Buffer.alloc(19)
  bytes.write('OpusHead')
  bytes[8] = bytes[9] = 1
  bytes.writeUInt16LE(skip, 10)
  bytes.writeUInt32LE(24000, 12)
  bytes.writeInt16LE(-384, 16)
  return bytes
}

function page(parts, flags = 0, granule = 0, serial = 1) {
  const header = Buffer.alloc(27)
  header.write('OggS')
  header[5] = flags
  header.writeBigInt64LE(BigInt(granule), 6)
  header.writeUInt32LE(serial, 14)
  header[26] = parts.length
  return Buffer.concat([header, Buffer.from(parts.map(p => p.length)), ...parts])
}

function collect() {
  const packets = []
  const stream = new Demuxer((bytes, info) => packets.push({bytes: Buffer.from(bytes), ...info}))
  return {stream, packets}
}

test('arbitrary chunks and chained streams reset pre-skip, granule origin and codec state', () => {
  function track(serial) {
    return Buffer.concat([
      page([head(1000)], 2, 0, serial), page([tags], 0, 0, serial),
      page([frame], 0, 3960, serial), page([frame, frame], 4, 5800, serial)
    ])
  }
  const bytes = Buffer.concat([track(1), track(1), track(2)])
  for (const step of [1, 13, 27, 256, bytes.length]) {
    const {stream, packets} = collect()
    for (let i = 0; i < bytes.length; i += step) stream.push(bytes.subarray(i, i + step))
    stream.finish()
    const common = {bytes: frame, gain: -1.5, duration: 960}
    const expected = [
      {...common, preSkip: 960, trimEnd: 0, start: true},
      {...common, preSkip: 40, trimEnd: 0, start: false},
      {...common, preSkip: 0, trimEnd: 80, start: false}
    ]
    assert.deepEqual(packets, [...expected, ...expected, ...expected])
  }
})

test('continued packets, zero termination and multiple packets in one EOS page', () => {
  const {stream, packets} = collect()
  const first = Buffer.alloc(255, 0xf8)
  stream.push(page([head()], 2))
  stream.push(page([tags]))
  stream.push(page([first], 0, -1))
  assert.equal(packets.length, 0)
  stream.push(page([Buffer.alloc(0), frame, frame], 5, 1800))
  assert.equal(packets.length, 3)
  assert.deepEqual(packets[0].bytes, first)
  assert.deepEqual(packets.map(p => [p.preSkip, p.trimEnd]), [[312, 0], [0, 120], [0, 960]])
  stream.finish()
})

test('deliver complete packets immediately, permit TTSEnded without EOS and silent replies', () => {
  collect().stream.finish()
  const {stream, packets} = collect()
  stream.push(page([head()], 2))
  stream.push(page([tags]))
  stream.push(page([frame], 0, 960))
  assert.equal(packets.length, 1)
  stream.finish()
  assert.throws(() => stream.push(page([frame])), /finished/)
})

test('Opus duration supports SILK, hybrid, CELT and all frame count codes', () => {
  const durations = [480, 960, 1920, 2880, 480, 960, 1920, 2880, 480, 960, 1920, 2880,
    480, 960, 480, 960, 120, 240, 480, 960, 120, 240, 480, 960, 120, 240, 480, 960, 120, 240, 480, 960]
  durations.forEach((size, config) => assert.equal(Demuxer.duration([config << 3]), size))
  assert.equal(Demuxer.duration([1]), 960)
  assert.equal(Demuxer.duration([2]), 960)
  assert.equal(Demuxer.duration([3, 0xc0 | 12]), 5760)
  for (const packet of [[], [3], [3, 0], [3, 13]]) assert.throws(() => Demuxer.duration(packet))
})

test('reject truncated data, malformed headers, wrong serials and oversized continuations', () => {
  const intro = Buffer.concat([page([head()], 2), page([tags])])
  const audio = page([frame], 0, 960)
  for (const partial of [intro, intro.subarray(0, 8), Buffer.concat([intro, audio.subarray(0, -1)]),
    Buffer.concat([intro, page([Buffer.alloc(255)])])]) {
    const {stream} = collect()
    stream.push(partial)
    assert.throws(() => stream.finish(), /Incomplete/)
  }
  const stereo = head()
  stereo[9] = 2
  for (const bytes of [Buffer.alloc(27), page([stereo], 2), page([tags], 2),
    page([head(), frame], 2), page([head()], 3)]) {
    assert.throws(() => collect().stream.push(bytes))
  }
  for (const extra of [page([frame], 0, 960, 2), page([frame], 1), page([Buffer.alloc(0)]),
    Buffer.concat([page([Buffer.alloc(255)]), audio])]) {
    assert.throws(() => collect().stream.push(Buffer.concat([intro, extra])))
  }
  const {stream} = collect()
  stream.push(intro)
  stream.push(page(Array(255).fill(Buffer.alloc(255))))
  assert.throws(() => stream.push(page(Array(3).fill(Buffer.alloc(255)), 1)), /large/)
})
