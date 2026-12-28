// The game controls (runtime/game-input.js) on the page's real markup and
// styles in headless Chromium: touch overlay on a phone only, sliding and
// several fingers, sticks, keyboard, mouse camera, controllers, pause.
import {loadPlaywright,serve} from './tools/browser-test.mjs';

const {chromium,devices}=loadPlaywright();
const server=await serve(),url=`http://127.0.0.1:${server.address().port}/`;
const browser=await chromium.launch();
const expect=(cond,message)=>{if(!cond)throw new Error(message);};
const near=(a,b,by=.03)=>Math.abs(a-b)<=by;

async function open(options,pads=0){
  const {defaultBrowserType,...device}=options;
  const context=await browser.newContext(device),page=await context.newPage();
  const errors=[];page.on('pageerror',e=>errors.push(e.message));
  await page.goto(`${url}__test__.html`);
  await page.evaluate(async pads=>{
    const doc=new DOMParser().parseFromString(await (await fetch('/index.html')).text(),'text/html');
    const styles=[...doc.querySelectorAll('link[rel=stylesheet][href^="styles/"]')].map(l=>new Promise(done=>{
      const link=document.createElement('link');link.rel='stylesheet';link.href=l.getAttribute('href');link.onload=link.onerror=done;document.head.append(link);}));
    const meta=document.createElement('meta');meta.name='viewport';meta.content='width=device-width,initial-scale=1,viewport-fit=cover';document.head.append(meta);
    await Promise.all(styles);
    const view=document.importNode(doc.getElementById('runtimeView'),true);view.classList.remove('hidden');
    document.body.append(view);document.body.dataset.state='RUNNING';document.getElementById('bootOverlay').classList.add('hidden');
    // Controllers the test plugs in.
    globalThis.testPads=[];navigator.getGamepads=()=>globalThis.testPads;
    globalThis.makePad=(o={})=>({id:'Xbox Wireless Controller (STANDARD GAMEPAD Vendor: 045e Product: 02fd)',index:0,connected:true,mapping:'standard',
      buttons:Array.from({length:17},(_,i)=>{const value=o[i]||0;return {pressed:value>.5,value};}),axes:o.axes||[0,0,0,0],
      vibrationActuator:{playEffect:async(type,p)=>{globalThis.rumbled=p;},reset:async()=>{globalThis.rumbled=null;}}});
    const {installGameInput}=await import('/runtime/game-input.js');
    globalThis.state='RUNNING';globalThis.settings={touchControls:'auto',mouseLook:true,mouseSensitivity:1,gamepadEnabled:true,controllerRumble:true};globalThis.events=[];
    const runtime={setKey(k,on){events.push(`${on?'+':'-'}${k}`);const g=(globalThis.render360GuestInput??={keys:new Set()});on?g.keys.add(k):g.keys.delete(k);},
      setAnalog(lx,ly,rx,ry){Object.assign(globalThis.render360GuestInput??={keys:new Set()},{lx,ly,rx,ry});}};
    globalThis.input=installGameInput({runtime,getState:()=>state,getSettings:()=>settings,onPause(){state='PAUSED';events.push('pause');},onResume(){state='RUNNING';events.push('resume');}});
    await new Promise(r=>setTimeout(r,100));
  },pads);
  const read=()=>page.evaluate(()=>{const g=globalThis.render360GuestInput||{keys:new Set()};return {keys:[...g.keys].sort().join(),lx:g.lx||0,ly:g.ly||0,rx:g.rx||0,ry:g.ry||0,lt:g.lt||0,rt:g.rt||0,pads:g.pads?.length||0,
    mode:input.mode,overlay:getComputedStyle(document.getElementById('controllerLayer')).display!=='none'&&getComputedStyle(document.getElementById('controllerLayer')).visibility!=='hidden'&&document.getElementById('leftStick').getBoundingClientRect().width>0,events:events.splice(0).join(' ')};});
  const box=selector=>page.evaluate(s=>{const r=document.querySelector(s).getBoundingClientRect();return {x:r.left+r.width/2,y:r.top+r.height/2,w:r.width,h:r.height};},selector);
  const settle=(ms=60)=>page.waitForTimeout(ms);
  return {context,page,errors,read,box,settle};
}
const key=k=>`#controllerLayer [data-key="${k}"]`;

// --- Phone ------------------------------------------------------------------
for(const name of ['iPhone 11 landscape','iPhone 11']){
  const {context,page,errors,read,box,settle}=await open(devices[name]);
  const cdp=await context.newCDPSession(page),touch=(type,points)=>cdp.send('Input.dispatchTouchEvent',{type,touchPoints:points.map((p,i)=>({x:p.x,y:p.y,id:p.id??i}))});
  let s=await read();
  expect(s.overlay&&s.mode==='touch',`${name}: touch controls are shown: ${JSON.stringify(s)}`);
  // Every control lies on the screen, is big enough for a thumb, and no two overlap.
  const layout=await page.evaluate(()=>[...document.querySelectorAll('#controllerLayer [data-key],#leftStick,#rightStick,#dpad,#pauseButton')].map(e=>{const r=e.getBoundingClientRect();return {n:e.dataset.key||e.id,l:r.left,t:r.top,r:r.right,b:r.bottom};}));
  const size=page.viewportSize();
  for(const a of layout){
    expect(a.r-a.l>=30&&a.b-a.t>=26,`${name}: ${a.n} is too small (${Math.round(a.r-a.l)}x${Math.round(a.b-a.t)})`);
    expect(a.l>=0&&a.t>=0&&a.r<=size.width+.5&&a.b<=size.height+.5,`${name}: ${a.n} is off the screen`);
    for(const b of layout)if(a!==b&&a.l<b.r-2&&b.l<a.r-2&&a.t<b.b-2&&b.t<a.b-2){
      const round=n=>/^[ABXY]$|Stick|dpad|^[LR][S]$/.test(n); // circles: compare centers
      const d=Math.hypot((a.l+a.r-b.l-b.r)/2,(a.t+a.b-b.t-b.b)/2),reach=(Math.min(a.r-a.l,a.b-a.t)+Math.min(b.r-b.l,b.b-b.t))/2;
      expect(round(a.n)&&round(b.n)&&d>=reach-3,`${name}: ${a.n} overlaps ${b.n}`);
    }
  }
  const [A,B,stick,dpad]=[await box(key('A')),await box(key('B')),await box('#leftStick'),await box('#dpad')];
  await touch('touchStart',[A]);await settle();s=await read();expect(s.keys==='A',`${name}: A pressed: ${s.keys}`);
  // The finger slides to B, while another holds the stick to the right.
  await touch('touchMove',[B]);await settle();s=await read();expect(s.keys==='B',`${name}: slid to B: ${s.keys}`);
  await touch('touchStart',[{...B,id:0},{...stick,id:1}]);await touch('touchMove',[{...B,id:0},{x:stick.x+stick.w,y:stick.y,id:1}]);await settle();
  s=await read();expect(s.keys==='B'&&near(s.lx,1)&&near(s.ly,0),`${name}: stick with a button held: ${JSON.stringify(s)}`);
  await touch('touchEnd',[]);await settle();s=await read();expect(s.keys===''&&s.lx===0&&s.ly===0,`${name}: all released: ${JSON.stringify(s)}`);
  await touch('touchStart',[{x:dpad.x+dpad.w*.3,y:dpad.y-dpad.h*.3}]);await settle();s=await read();expect(s.keys==='RIGHT,UP',`${name}: D-pad diagonal: ${s.keys}`);
  await touch('touchEnd',[]);await settle();
  // A drag on the empty right side turns the camera and stops with the finger.
  const free=await page.evaluate(()=>{for(let y=innerHeight*.3;y<innerHeight*.8;y+=10)for(let x=innerWidth*.55;x<innerWidth*.98;x+=10){const near=[...document.querySelectorAll('#controllerLayer [data-key],.stick,.dpad')].some(e=>{const r=e.getBoundingClientRect();return x>r.left-30&&x<r.right+30&&y>r.top-30&&y<r.bottom+30;});if(!near)return {x,y};}return null;});
  expect(free,`${name}: no room to drag the camera`);
  await touch('touchStart',[free]);
  // Some Chromium versions report no movement for driven moves of a captured mouse.
  let turned=0;for(let i=1;i<=10;i++){await touch('touchMove',[{x:free.x+i*9,y:free.y}]);await settle(16);turned=Math.max(turned,(await read()).rx);}
  expect(turned>.25,`${name}: camera drag: ${turned}`);
  await touch('touchEnd',[]);await settle(80);expect((await read()).rx===0,`${name}: the camera stops with the finger`);
  // A controller takes over; touching the screen brings the controls back.
  await page.evaluate(()=>{testPads=[makePad({0:1})];});await settle(100);s=await read();
  expect(s.mode==='gamepad'&&!s.overlay&&s.keys==='A',`${name}: controller hides the touch controls: ${JSON.stringify(s)}`);
  await page.evaluate(()=>{testPads=[];});await touch('touchStart',[free]);await touch('touchEnd',[]);await settle();s=await read();
  expect(s.mode==='touch'&&s.overlay,`${name}: touching brings them back: ${JSON.stringify(s)}`);
  await page.evaluate(()=>{settings.touchControls='never';input.applySettings();});expect(!(await read()).overlay,`${name}: touch controls off in settings`);
  expect(!errors.length,errors.join());await context.close();
  console.log(`TOUCH ${name}=PASS`);
}

// --- Desktop ------------------------------------------------------------------
{
  const {context,page,errors,read,box,settle}=await open({viewport:{width:1280,height:800}});
  let s=await read();expect(!s.overlay&&s.mode==='keyboard',`desktop: no touch controls: ${JSON.stringify(s)}`);
  await page.keyboard.down('KeyW');await page.keyboard.down('KeyD');await page.keyboard.down('Space');await settle();s=await read();
  expect(s.keys==='A'&&near(s.lx,.707)&&near(s.ly,-.707),`desktop: W+D+Space: ${JSON.stringify(s)}`);
  await page.keyboard.up('KeyW');await page.keyboard.up('KeyD');await page.keyboard.up('Space');await page.keyboard.press('Enter',{delay:50});await settle();s=await read();
  expect(s.keys===''&&s.lx===0&&/\+START -START/.test(s.events),`desktop: Enter is Start: ${JSON.stringify(s)}`);
  // Click the game: the mouse steers the camera and its buttons pull triggers.
  await page.mouse.click(640,400);await settle(300);
  expect(await page.evaluate(()=>document.pointerLockElement?.id==='runtimeView'),'desktop: the click captures the mouse');
  // Some Chromium versions report no movement for driven moves of a captured mouse.
  let turned=0;for(let i=1;i<=15;i++){await page.evaluate(()=>dispatchEvent(new MouseEvent('mousemove',{movementX:14})));await settle(16);turned=Math.max(turned,(await read()).rx);}
  expect(turned>.25,`desktop: mouse camera: ${turned}`);await settle(150);expect((await read()).rx===0,'desktop: the camera stops with the mouse');
  await page.mouse.down();await settle();s=await read();expect(s.keys!=='',`desktop: mouse button: ${JSON.stringify(s)}`);await page.mouse.up();
  await page.evaluate(()=>document.exitPointerLock());await settle(200);
  // A new key for A, kept across the change.
  await page.evaluate(()=>{const b=structuredClone(input.bindings);b.A=['KeyP'];input.setBindings(b);});
  await page.keyboard.down('KeyP');await settle();expect((await read()).keys==='A','desktop: rebound key');await page.keyboard.up('KeyP');
  await page.evaluate(()=>input.resetBindings());
  // Two controllers: buttons, analog triggers, sticks, player 2, rumble.
  await page.evaluate(()=>{globalThis.render360ModernTitle={bootstrap:{exports:{r360_input_vibration:user=>user===0?0x80004000:0}}};
    testPads=[makePad({3:1,7:.5,axes:[.02,-1,.5,0]}),makePad({1:1})];});
  await settle(120);s=await read();
  expect(s.keys==='RT,Y'&&near(s.rt,.5)&&near(s.ly,-1)&&s.lx<.05&&s.rx>.3&&s.pads===1&&s.mode==='gamepad',`controller: ${JSON.stringify(s)}`);
  expect(await page.evaluate(()=>rumbled&&Math.abs(rumbled.strongMagnitude-.5)<.01&&Math.abs(rumbled.weakMagnitude-.25)<.01),'controller: rumble');
  // Pulled out mid-game: nothing stays held and the game pauses.
  await page.evaluate(()=>{const e=new Event('gamepaddisconnected');e.gamepad=testPads[0];testPads=[];dispatchEvent(e);});await settle(80);s=await read();
  expect(s.keys===''&&s.ly===0&&/pause/.test(s.events),`controller unplugged: ${JSON.stringify(s)}`);
  await page.keyboard.press('Escape');await settle();expect(/resume/.test((await read()).events),'Esc resumes');
  await page.keyboard.press('Escape');await settle();expect(/pause/.test((await read()).events),'Esc pauses');
  await page.evaluate(()=>{state='RUNNING';});await page.keyboard.down('KeyW');await page.evaluate(()=>dispatchEvent(new Event('blur')));await settle();
  expect((await read()).ly===0,'keys do not stick when the window loses focus');
  expect(!errors.length,errors.join());await context.close();
  console.log('DESKTOP_KEYBOARD_MOUSE_CONTROLLER=PASS');
}
await browser.close();server.close();
console.log('GAME_INPUT_BROWSER=PASS');
