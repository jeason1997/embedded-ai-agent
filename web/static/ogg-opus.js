// Ogg pages, packets and WebSocket messages have independent boundaries.
// Keep at most one page and one unfinished packet between calls. Timestamps,
// pre-skip and end padding use the Opus clock (48 kHz), not the source rate.
class OggOpusDemuxer {
  constructor(onPacket) {
    this.onPacket = onPacket
    this.page = new Uint8Array(27 + 255 + 255 * 255)
    this.header = new DataView(this.page.buffer)
    this.used = 0
    this.target = 27
    this.packet = new Uint8Array(65536) // Bound continued packets, including tags.
    this.length = 0
    this.serial = null
    this.finished = false
  }

  push(bytes) {
    if (this.finished) throw Error('Ogg stream already finished')
    let offset = 0
    while (offset < bytes.length) {
      const count = Math.min(this.target - this.used, bytes.length - offset)
      this.page.set(bytes.subarray(offset, offset + count), this.used)
      this.used += count
      offset += count
      if (this.used !== this.target) continue

      const headerSize = 27 + this.page[26]
      if (this.used === 27) {
        if (this.header.getUint32(0) !== 0x4f676753 || this.page[4] !== 0 || this.page[5] > 7)
          throw Error('Invalid Ogg page')
        this.target = headerSize
      }
      if (this.used === headerSize) {
        for (let i = 27; i < headerSize; ++i) this.target += this.page[i]
      }
      if (this.used === this.target) {
        this.readPage(headerSize)
        this.used = 0
        this.target = 27
      }
    }
  }

  finish() {
    // TTSEnded can follow a complete packet without an EOS flag, or a
    // completely silent reply (e.g. when the provider skips a code block).
    if (this.used || this.length || (this.serial !== null && (this.index < 3 || this.skip)))
      throw Error('Incomplete Ogg Opus stream')
    this.finished = true
  }

  readPage(body) {
    const flags = this.page[5]
    const serial = this.header.getUint32(14, true)
    if (Boolean(flags & 1) !== Boolean(this.length)) throw Error('Invalid Ogg continuation')
    if (this.serial === null || (flags & 2)) {
      // Doubao can chain streams with the same serial in a single reply.
      if (this.length || (this.serial !== null && this.index < 2)) throw Error('Invalid Ogg chain')
      this.serial = serial
      this.index = 0
      this.cursor = 0
    } else if (this.ended || this.serial !== serial) {
      throw Error('Unexpected Ogg stream')
    }
    this.ended = Boolean(flags & 4)

    const packets = []
    let samples = 0
    for (let i = 27; i < 27 + this.page[26]; ++i) {
      const size = this.page[i]
      if (this.length + size > this.packet.length) throw Error('Ogg packet too large')
      this.packet.set(this.page.subarray(body, body + size), this.length)
      this.length += size
      body += size
      if (size === 255) continue
      const packet = this.packet.slice(0, this.length)
      this.length = 0
      if (this.index < 2) {
        this.readHeader(packet)
      } else {
        const duration = OggOpusDemuxer.duration(packet)
        const preSkip = Math.min(this.skip, duration)
        this.skip -= preSkip
        samples += duration
        packets.push({packet, info: {duration, preSkip, trimEnd: 0, gain: this.gain, start: this.index === 2}})
      }
      ++this.index
    }

    // Granules count decoded samples including pre-skip. The first audio
    // page can start at a non-zero offset. Only the EOS page can trim audio.
    const granule = Number(this.header.getBigInt64(6, true))
    if (samples && !this.cursor && !this.ended && granule > samples) this.cursor = granule - samples
    if (this.ended && granule > 0 && granule >= this.cursor) {
      let padding = this.cursor + samples - granule
      for (let i = packets.length - 1; i >= 0 && padding > 0; --i) {
        const {info} = packets[i]
        info.trimEnd = Math.min(info.duration - info.preSkip, padding)
        padding -= info.duration
      }
    }
    this.cursor += samples
    for (const {packet, info} of packets) this.onPacket(packet, info)
  }

  readHeader(packet) {
    const tag = String.fromCharCode(...packet.subarray(0, 8))
    if (this.index === 1) {
      if (tag !== 'OpusTags') throw Error('Missing OpusTags')
      return
    }
    if (tag !== 'OpusHead' || packet.length < 19 || packet[8] > 15 || packet[9] !== 1 || packet[18] !== 0)
      throw Error('Expected mono OpusHead')
    const head = new DataView(packet.buffer)
    this.skip = head.getUint16(10, true)
    this.gain = head.getInt16(16, true) / 256
  }

  // RFC 6716 section 3.1: SILK, hybrid and CELT frame sizes, then frame count.
  static duration(packet) {
    const toc = packet[0]
    const config = toc >> 3
    const size = config < 12 ? Math.min(2880, 480 << (config & 3))
      : config < 16 ? 480 << (config & 1) : 120 << (config & 3)
    const code = toc & 3
    const frames = code === 0 ? 1 : code === 3 ? packet[1] & 63 : 2
    if (!packet.length || !frames || size * frames > 5760) throw Error('Invalid Opus duration')
    return size * frames
  }
}
