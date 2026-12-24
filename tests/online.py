"""Run with uv run --with playwright --with pillow python tests/online.py URL."""
import sys
from playwright.sync_api import sync_playwright

url = sys.argv[1]
errors = []
with sync_playwright() as pw:
    browser = pw.chromium.launch(executable_path='/usr/bin/chromium', args=['--enable-unsafe-swiftshader','--disable-dev-shm-usage'])
    def join(touch=False):
        page = browser.new_page(viewport={'width':844,'height':390},has_touch=touch,is_mobile=touch)
        page.on('pageerror',lambda e: errors.append(str(e)))
        page.goto(url)
        page.wait_for_function('window.Module && Module.delveSaveReady')
        page.wait_for_function("Module.mine?.id > 0",timeout=8000)
        assert page.evaluate('!!Module.mine?.id'), 'opening the game did not join the room'
        return page
    a, b = join(), join(True)
    assert a.evaluate('Module.mine.id') != b.evaluate('Module.mine.id')
    assert a.evaluate('Module.mine.seed') == b.evaluate('Module.mine.seed')
    for p in (a,b): p.wait_for_function('Module.mine.count >= 2')
    print('Automatic join before input: two unique miners, seed',a.evaluate('Module.mine.seed'))
    def state(page):
        return page.evaluate('() => {let {id,slot,x,y,count,seals,gear,tick,kills}=Module.mine;return {id,slot,x,y,count,seals,gear,tick,kills}}')
    a.wait_for_timeout(450)
    a.screenshot(path='build/online-start.png')
    b.screenshot(path='build/online-phone.png')
    print('Spawn:',state(a),state(b))
    assert b.evaluate("Module.mine.touch"), 'Touch controls must appear without a start tap'
    # Browser B mines the first chest using the right stick. A forges the drill.
    c=b.context.new_cdp_session(b)
    def thumb(kind,x=0,y=0):
        c.send('Input.dispatchTouchEvent',dict(type='touch'+kind,touchPoints=[] if kind=='End' else [dict(x=x,y=y,id=1)]))
    thumb('Start',679,306); thumb('Move',720,306)
    a.wait_for_function('Module.mine.seals === 1',timeout=4500)
    thumb('End')
    b.wait_for_function('Module.mine.seals === 1')
    a.keyboard.down('c'); a.wait_for_timeout(200); a.keyboard.up('c')
    a.keyboard.down('Enter'); a.wait_for_timeout(200); a.keyboard.up('Enter')
    b.wait_for_function('Module.mine.gear & 1',timeout=3500)
    a.keyboard.down('c'); a.wait_for_timeout(200); a.keyboard.up('c')
    print('Shared chest and forged drill:',state(a),state(b))
    initial = state(a)
    a.keyboard.down('s')
    a.wait_for_function('y => Module.mine.y > y+2',arg=initial['y'],timeout=4500)
    a.keyboard.up('s')
    b.screenshot(path='build/online-pit.png')
    # Walk B towards the same hole; no digging on B.
    thumb('Start',93,306); thumb('Move',66,306)
    b.wait_for_function('x => Module.mine.x < x+.39',arg=initial['x'], timeout=4000)
    thumb('End')
    b.wait_for_function('y => Module.mine.y > y+1',arg=initial['y'],timeout=3000)
    print('Both fell through the same terrain:',state(a),state(b))
    old=state(b)['id']
    b.evaluate('Module.mine.ws.close()')
    b.wait_for_function('id => Module.mine.id && Module.mine.id !== id && Module.mine.count===2',arg=old,timeout=10000)
    assert state(b)['gear'] & 1 and state(b)['seals']==1
    print('Automatic reconnection and late snapshot:', state(b))
    b.close()
    a.wait_for_function('Module.mine.count === 1',timeout=5000)
    assert not errors, errors
    browser.close()
