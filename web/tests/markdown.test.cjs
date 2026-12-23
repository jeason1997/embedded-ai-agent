// The local page includes both the lexer and renderer.
const assert = require('node:assert/strict')
const fs = require('node:fs')
const path = require('node:path')
const test = require('node:test')
const vm = require('node:vm')

const page = fs.readFileSync(path.join(__dirname, '../static/index.html'), 'utf8')
const escape = page.match(/^const esc=.*$/m)[0]
const markdown = page.slice(page.indexOf('/* ---------------- code-aware markdown'),
  page.indexOf("document.addEventListener('click'"))
const render = vm.runInNewContext(escape + '\n' + markdown + '\nrenderMarkdown', { URL })

test('the desktop source page keeps the licensed lexer inline', () => {
  assert.deepEqual([...page.matchAll(/<script src="([^"]+)"/g)].map(m=>m[1]),
    ['/static/ogg-opus.js','/static/opus-playback.js'])
  assert.match(markdown, /Copyright \(c\) 2018\+, MarkedJS/)
  assert.match(markdown, /Permission is hereby granted/)
})

test('headings, paragraphs, hard wraps and emphasis render in Chinese replies', () => {
  for (let level = 1; level <= 6; level++) {
    assert.equal(render('#'.repeat(level) + ' 说明'), '<h' + level + '>说明</h' + level + '>')
  }
  const result = render('第一行\n第二行\n\n**重点** *说明* ~~移除~~\n\n---\n\n`**原样**`')
  assert.match(result, /<p>第一行<br>第二行<\/p>/)
  assert.match(result, /<strong>重点<\/strong> <em>说明<\/em> <del>移除<\/del>/)
  assert.match(result, /<hr><p><code>\*\*原样\*\*<\/code><\/p>/)
})

test('ordered, nested and quoted lists retain structure and numbering', () => {
  const result = render('3. 检查\n   - 供电\n   - 接线\n4. 重启\n\n> 提示\n>\n> 1. 再试一次')
  assert.match(result, /<ol start="3"><li>检查<ul><li>供电<\/li><li>接线<\/li><\/ul><\/li><li>重启<\/li><\/ol>/)
  assert.match(result, /<blockquote><p>提示<\/p><ol><li>再试一次<\/li><\/ol><\/blockquote>/)
})

test('tables can scroll horizontally and render aligned rich cells', () => {
  const result = render('| 型号 | 状态 | 电压 |\n| :--- | :---: | ---: |\n| **C3** | `A\\|B` | 3.3 V |')
  assert.match(result, /class="md-table"[^>]*><table><thead>/)
  assert.match(result, /<td><strong>C3<\/strong><\/td><td class="center"><code>A\|B<\/code><\/td><td class="right">3.3 V<\/td>/)
  assert.match(page, /\.md-table\s*\{[^}]*overflow-x:\s*auto/)
})

test('incomplete and closed code fences share stable fold and copy controls', () => {
  const source = '```python\nprint("hello")\n```\n\n~~~c++\nint n = 1;'
  for (const end of ['', '\n~~~\n\n继续']) {
    const html = render(source + end, new Set([0]))
    assert.match(html, /class="codeblock" data-code="0"><summary>/)
    assert.match(html, /class="codeblock" data-code="1" open><summary>/)
    assert.equal((html.match(/class="codecopy"/g) || []).length, 2)
    assert.match(html, /<span class="lang">c\+\+<\/span>/)
    assert.match(html, /class="tok-keyword">int<\/span> n = <span class="tok-number">1<\/span>;/)
    assert.equal(html.endsWith('<p>继续</p>'), !!end)
  }
})

test('HTTP links open on user action only and images never load remote content', () => {
  const result = render('[**文档**](https://example.invalid/a?x=1&y=2) ![图示](https://example.invalid/private.png)')
  assert.match(result, /href="https:\/\/example\.invalid\/a\?x=1&amp;y=2"/)
  assert.match(result, /target="_blank" rel="noopener noreferrer nofollow"><strong>文档<\/strong>/)
  assert.match(result, /图片 · 图示/)
  assert.doesNotMatch(result, /<img|private\.png|\bsrc=/)
  assert.match(render('http://example.invalid/help'), /<a href="http:\/\/example.invalid\/help"/)
})

test('unsafe schemes, credentials and local API paths cannot become links', () => {
  for (const href of ['javaScript:alert(1)', 'javascript&#58;alert(1)', 'data:text/html,evil',
    'file:///etc/passwd', '//example.invalid/a', '/api/history', 'https://user:secret@example.invalid/']) {
    assert.doesNotMatch(render('[链接](' + href + ')'), /<a\b|href=/i)
  }
})

test('raw HTML, inline code, fence labels and incomplete streamed input stay inert', () => {
  const input = [
    '<script>alert(1)</script>', '<svg onload=alert(1)>', '<img src=x onerror=alert(1)>',
    '`<iframe src=x>`', '!["><img src=x>](url)', '```"><img src=x>\n</code></pre><svg onload=alert(1)>'
  ].join('\n\n')
  for (let end = 1; end <= input.length; end++) {
    const output = render(input.slice(0, end))
    assert.doesNotMatch(output, /<(script|iframe|img|svg|object|form|style)\b|<[^>]*\son\w+=/i)
  }
  assert.match(render(input), /&lt;script&gt;alert\(1\)&lt;\/script&gt;/)
})
