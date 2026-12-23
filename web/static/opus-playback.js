'use strict'

// The board's sample_rate describes the input to the Opus encoder. Opus
// granules, pre-skip and the browser decoder all use a 48 kHz sample clock.
const opusConfig = {codec:'opus', sampleRate:48000, numberOfChannels:1}

async function audioCapabilities(){
  const command = {type:'capabilities'}
  try{
    if(typeof OggOpusDemuxer === 'function' && typeof EncodedAudioChunk === 'function' &&
       typeof AudioDecoder === 'function' && (await AudioDecoder.isConfigSupported(opusConfig)).supported)
      command.audio_format = 'ogg_opus'
  }catch{ /* Unsupported browser. Leave the device in PCM mode. */ }
  return command
}

// A single playback owns the compressed queue and its decoder. The device can
// finish a long reply well ahead of playback. Keep the excess compressed
// until it is needed, and release everything immediately on interruption.
class OpusPlayback {
  constructor({lead, output, done, error}){
    this.lead = lead
    this.output = output
    this.done = done
    this.error = error
    this.queue = []
    this.head = 0
    this.pending = []
    this.position = 0
    this.demux = new OggOpusDemuxer((packet, info) => this.queue.push({packet, info}))
  }

  push(bytes){
    if(this.closed || this.ending)return
    try{
      this.demux.push(new Uint8Array(bytes))
      this.pump()
    }catch(e){ this.fail(e) }
  }

  finish(){
    if(this.closed || this.ending)return
    try{
      this.demux.finish()
      this.ending = true
      this.pump()
    }catch(e){ this.fail(e) }
  }

  close(){
    if(this.closed)return
    this.closed = true
    clearTimeout(this.timer)
    this.queue.length = this.pending.length = 0
    if(this.decoder && this.decoder.state !== 'closed')this.decoder.close()
  }

  fail(e){
    if(this.closed)return
    this.close()
    this.error(e)
  }

  decodeFrame(frame){
    try{
      if(this.closed)return
      const info = this.pending.shift()
      if(!info || frame.numberOfFrames !== info.duration || frame.sampleRate !== opusConfig.sampleRate)
        throw Error('Unexpected Opus frame size')
      const count = info.duration - info.preSkip - info.trimEnd
      if(count){
        const samples = new Float32Array(count)
        frame.copyTo(samples, {planeIndex:0, format:'f32-planar', frameOffset:info.preSkip, frameCount:count})
        if(info.gain){
          const scale = 10 ** (info.gain / 20)
          for(let i=0;i<count;i++)samples[i] *= scale
        }
        this.output(samples, frame.sampleRate)
      }
      this.pump()
    }catch(e){ this.fail(e) }
    finally{ frame.close() }
  }

  pump(){
    if(this.closed || this.draining || this.timer)return
    try{
      while(this.head < this.queue.length){
        // Limit both WebCodecs' internal queue and the scheduled PCM lead.
        if(this.pending.length >= 16)return
        if(this.lead() >= 4){
          this.timer = setTimeout(()=>{ this.timer = 0; this.pump() }, 200)
          return
        }
        const {packet, info} = this.queue[this.head]
        if(info.start && this.decoder)return this.drain()
        if(!this.decoder){
          this.decoder = new AudioDecoder({
            output:frame=>this.decodeFrame(frame), error:e=>this.fail(e)
          })
          // Raw Opus packets. The demuxer handles Ogg headers and trimming.
          this.decoder.configure(opusConfig)
        }
        this.queue[this.head++] = null
        this.pending.push(info)
        const timestamp = Math.round(this.position * 1e6 / opusConfig.sampleRate)
        this.position += info.duration
        this.decoder.decode(new EncodedAudioChunk({type:'key', timestamp, data:packet}))
      }
      this.head = this.queue.length = 0
      if(this.ending){
        if(this.decoder)return this.drain()
        this.close()
        this.done()
      }
    }catch(e){ this.fail(e) }
  }

  // Wait for all outstanding output before a new logical stream or the final
  // short buffer. A close during flush must never resurrect old audio.
  async drain(){
    this.draining = true
    try{
      await this.decoder.flush()
      if(this.closed)return
      if(this.pending.length)throw Error('Missing decoded Opus frames')
      this.decoder.close()
      this.decoder = null
      this.draining = false
      this.pump()
    }catch(e){ this.fail(e) }
  }
}
