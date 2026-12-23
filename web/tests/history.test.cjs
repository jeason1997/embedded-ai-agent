const assert = require('node:assert/strict')
const fs = require('node:fs')
const path = require('node:path')
const test = require('node:test')
const vm = require('node:vm')
const page = fs.readFileSync(path.join(__dirname, '../static/index.html'), 'utf8')
const protocol = page.match(/<script id="device-protocol">([\s\S]*?)<\/script>/)[1]
const {FlashHistory,replayCommands} = vm.runInNewContext(
  protocol+'\n({FlashHistory,replayCommands})',{TextEncoder,URL,setTimeout,clearTimeout})
const room={provider:'example',conversation_id:'room'}

test('the page requests only Flash history and keeps no local transcripts',()=>{
  assert.doesNotMatch(page,/localStorage|sessionStorage|indexedDB|\/api\/(history|messages|conversations)/)
  assert.doesNotMatch(page,/historyHint|historyScope/)
  assert.match(page,/selectConversation\(conversations\[0\].id,true\)/)
  assert.match(page,/const MAX_LOADED=30\b/)
})

test('paging uses board sequence numbers and replies from separate requests cannot mix',async()=>{
  const sent=[]
  const history=new FlashHistory(cmd=>sent.push(JSON.parse(cmd)))
  const listing=history.query('list'), reading=history.query('read',room,123)
  assert.deepEqual(sent[1],{type:'history',op:'read',request_id:2,before:123,...room})
  const part=(request_id,part,data)=>history.receive({type:'history',request_id,part,...data})
  part(1,'room',{...room,title:'简短\n 问题'})
  for(const seq of [114,101]){
    part(2,'turn',{seq,message_id:'12345678901234567890',question_id:'0007'})
    part(2,'user',{text:'{"user":{"time":2},"assistant":{"time":3}}\n'})
    part(2,'user',{text:'提问'+seq})
    part(2,'assistant',{text:'回答'})
    part(2,'assistant',{text:String(seq)})
  }
  part(2,'end',{ok:true,next_before:101})
  part(1,'end',{ok:true,next_before:0})
  const page=await reading,list=await listing
  assert.equal(list.rooms[0].title,'简短 问题')
  assert.equal(list.has_more,false)
  assert.equal(page.next_before,101)
  assert.equal(page.has_more,true)
  assert.equal(page.messages.map(m=>m.content).join(','),'提问101,回答101,提问114,回答114')
  assert.equal(page.messages[0].time,2)
  assert.equal(page.messages[1].time,3)
  assert.equal(page.messages[0].speech_ref,undefined)
  const info={provider:room.provider,speech_by_id:true}
  const [command]=replayCommands(page.messages[1],room.provider,room.conversation_id,info)
  assert.deepEqual(JSON.parse(JSON.stringify(command)),{type:'speak',speech_ref:{
    message_id:'12345678901234567890',conversation_id:'room',question_id:'0007'}})
})

test('a disconnect or a failed page discards partial results', async()=>{
  const history=new FlashHistory(()=>{})
  const broken=history.query('read',room)
  history.receive({request_id:1,part:'turn',seq:9})
  history.receive({request_id:1,part:'end',ok:true})
  await assert.rejects(broken,/历史记录不完整/)
  const error=history.query('remove',room)
  history.receive({request_id:2,part:'end',ok:false})
  await assert.rejects(error,/未能完成/)
  const disconnected=history.query('list')
  history.close()
  await assert.rejects(disconnected,/断开/)
  assert.equal(history.pending.size,0)
})
