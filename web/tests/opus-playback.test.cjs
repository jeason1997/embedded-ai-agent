const assert = require('node:assert/strict')
const fs = require('node:fs')
const path = require('node:path')
const test = require('node:test')
const vm = require('node:vm')

const script = name => fs.readFileSync(path.join(__dirname, '../static', name), 'utf8')
const OggOpusDemuxer = vm.runInNewContext(script('ogg-opus.js') + '\nOggOpusDemuxer')
const playback = new vm.Script(script('opus-playback.js') + '\n({audioCapabilities, OpusPlayback})')
const config = {codec: 'opus', sampleRate: 48000, numberOfChannels: 1}
const tick = () => new Promise(resolve => setImmediate(resolve))

// Keep the real demuxer in the playback path. Each Opus silence packet is 20 ms.
function track(count = 1, skip = 0, trim = 0, gain = 0) {
  const head = Buffer.alloc(19)
  head.write('OpusHead')
  head[8] = head[9] = 1
  head.writeUInt16LE(skip, 10)
  head.writeUInt32LE(24000, 12)
  head.writeInt16LE(gain * 256, 16)
  function page(seq, flags, packets, samples = 0) {
    const header = Buffer.alloc(27)
    header.write('OggS')
    header[5] = flags
    header.writeUInt32LE(samples, 6)
    header.writeUInt32LE(seq, 18)
    header[26] = packets.length
    return Buffer.concat([header, Buffer.from(packets.map(p => p.length)), ...packets])
  }
  const frames = Array(count).fill(Buffer.from([0xf8, 0xff, 0xfe]))
  return Buffer.concat([page(0, 2, [head]), page(1, 0, [Buffer.from('OpusTags\0\0\0\0\0\0\0\0')]),
    page(2, 4, frames, count * 960 - trim)])
}

test('negotiate Ogg only with a demuxer, WebCodecs and confirmed mono Opus support', async () => {
  const legacy = {type: 'capabilities'}
  const AudioDecoder = class { static async isConfigSupported(options) {
    assert.deepEqual({...options}, config)
    return {supported: true, config: options}
  } }
  const available = {OggOpusDemuxer, AudioDecoder, EncodedAudioChunk: class {}}
  for (const env of [{}, {...available, OggOpusDemuxer: undefined}, {...available, AudioDecoder: undefined},
    {...available, EncodedAudioChunk: undefined},
    {...available, AudioDecoder: class { static async isConfigSupported() { return {supported: false} } }},
    {...available, AudioDecoder: class { static async isConfigSupported() { throw Error('unsupported') } }}]) {
    assert.deepEqual({...await playback.runInNewContext(env).audioCapabilities()}, legacy)
  }
  assert.deepEqual({...await playback.runInNewContext(available).audioCapabilities()},
    {...legacy, audio_format: 'ogg_opus'})
})

// Explicitly drive output, flush and timers so cancellation races are reproducible.
function setup() {
  const log = {decoders: [], audio: [], errors: [], done: 0, lead: 0, timers: new Set()}
  class AudioDecoder {
    constructor({output, error}) {
      this.output = output
      this.error = error
      this.chunks = []
      log.decoders.push(this)
    }
    configure(options) { this.config = {...options} }
    decode(chunk) { this.chunks.push(chunk) }
    flush() { return new Promise((resolve, reject) => { this.resolve = resolve; this.reject = reject }) }
    close() { this.state = 'closed' }
    emit(numberOfFrames = 960) {
      let closed = false
      this.output({
        numberOfFrames, sampleRate: 48000,
        copyTo(dest, opts) {
          assert.equal(opts.planeIndex, 0)
          assert.equal(opts.format, 'f32-planar')
          assert.equal(opts.frameCount, dest.length)
          for (let i = 0; i < dest.length; ++i) dest[i] = (opts.frameOffset + i) / 1024
        },
        close() { closed = true }
      })
      assert.ok(closed)
    }
  }
  const {OpusPlayback} = playback.runInNewContext({
    OggOpusDemuxer, AudioDecoder,
    EncodedAudioChunk: class { constructor(chunk) { Object.assign(this, chunk) } },
    setTimeout(fn) { log.timers.add(fn); return fn },
    clearTimeout(fn) { log.timers.delete(fn) }
  })
  log.player = new OpusPlayback({
    lead: () => log.lead,
    output: (samples, rate) => log.audio.push({samples, rate}),
    done: () => log.done++,
    error: e => log.errors.push(e.message)
  })
  return log
}

test('trim pre-skip across packets, apply gain and remove EOS padding before playback', async () => {
  const log = setup()
  const bytes = track(2, 1000, 80, -6)
  log.player.push(bytes.subarray(0, 17))
  log.player.push(bytes.subarray(17))
  log.player.finish()
  const [decoder] = log.decoders
  assert.deepEqual(decoder.config, config)
  assert.deepEqual(decoder.chunks.map(c => c.timestamp), [0, 20000])
  assert.deepEqual([...decoder.chunks[0].data], [0xf8, 0xff, 0xfe])
  decoder.emit()
  assert.equal(log.audio.length, 0)
  decoder.emit()
  assert.equal(log.done, 0)
  decoder.resolve()
  await tick()
  assert.deepEqual(log.errors, [])
  assert.equal(log.done, 1)
  assert.equal(log.audio.length, 1)
  const [{samples, rate}] = log.audio
  assert.equal(rate, 48000)
  assert.equal(samples.length, 840)
  assert.equal(samples[0], Math.fround(40 / 1024 * 10 ** (-6 / 20)))
  assert.equal(samples[839], Math.fround(879 / 1024 * 10 ** (-6 / 20)))
})

test('chained streams wait for the old decoder, then restart with their own pre-skip', async () => {
  const log = setup()
  log.player.push(Buffer.concat([track(1, 312), track(1, 120)]))
  log.player.finish()
  assert.equal(log.decoders.length, 1)
  const [first] = log.decoders
  first.emit()
  first.resolve()
  await tick()
  assert.equal(first.state, 'closed')
  assert.equal(log.done, 0)
  const second = log.decoders[1]
  assert.equal(second.chunks[0].timestamp, 20000)
  second.emit()
  second.resolve()
  await tick()
  assert.equal(second.state, 'closed')
  assert.deepEqual(log.audio.map(a => a.samples.length), [648, 840])
  assert.equal(log.done, 1)
  assert.deepEqual(log.errors, [])
})

test('closing during flush discards queued streams, late output and abort errors', async () => {
  for (const abort of [true, false]) {
    const log = setup()
    log.player.push(Buffer.concat([track(), track()]))
    const [decoder] = log.decoders
    log.player.close()
    assert.equal(decoder.state, 'closed')
    decoder.emit()
    if (abort) decoder.reject(Error('AbortError'))
    else decoder.resolve()
    log.player.push(track())
    log.player.finish()
    await tick()
    assert.equal(log.decoders.length, 1)
    assert.equal(log.done, 0)
    assert.deepEqual(log.audio, [])
    assert.deepEqual(log.errors, [])
  }
})

test('bound pending decodes and pause at four seconds of scheduled playback', async () => {
  const log = setup()
  log.player.push(track(17))
  log.player.finish()
  const [decoder] = log.decoders
  assert.equal(decoder.chunks.length, 16)
  log.lead = 4
  for (let i = 0; i < 16; ++i) decoder.emit()
  assert.equal(decoder.chunks.length, 16)
  assert.equal(log.timers.size, 1)
  log.lead = 3
  const [resume] = log.timers
  log.timers.delete(resume)
  resume()
  assert.equal(decoder.chunks.length, 17)
  decoder.emit()
  decoder.resolve()
  await tick()
  assert.equal(log.audio.length, 17)
  assert.equal(log.done, 1)
  assert.deepEqual(log.errors, [])

  const cancelled = setup()
  cancelled.lead = 5
  cancelled.player.push(track())
  assert.equal(cancelled.timers.size, 1)
  cancelled.player.close()
  assert.equal(cancelled.timers.size, 0)
  assert.equal(cancelled.decoders.length, 0)
})

test('malformed, missing and unexpected frames close playback with one error', async () => {
  for (const problem of ['truncated', 'missing', 'wrong size']) {
    const log = setup()
    log.player.push(problem === 'truncated' ? track().subarray(0, -1) : track())
    log.player.finish()
    const [decoder] = log.decoders
    if (decoder) {
      if (problem === 'wrong size') decoder.emit(480)
      decoder.resolve()
      await tick()
      decoder.error(Error('late error'))
      assert.equal(decoder.state, 'closed')
    }
    assert.equal(log.errors.length, 1)
    assert.equal(log.done, 0)
    assert.deepEqual(log.audio, [])
  }
})
