// Player input for running games: touch overlay, keyboard, mouse and
// controllers, merged into the Xbox 360 pads the guest reads.
//
// Each source keeps its own state, so letting go of a key on one never
// releases a button held on another. The first controller, keyboard, mouse
// and touch share pad 1; further controllers are pads 2 to 4.

export const PAD_KEYS=['A','B','X','Y','LB','RB','LT','RT','BACK','START','LS','RS','UP','DOWN','LEFT','RIGHT'];
export const STICK_KEYS=['L_UP','L_DOWN','L_LEFT','L_RIGHT','R_UP','R_DOWN','R_LEFT','R_RIGHT'];
export const ACTION_LABELS={
  A:'A',B:'B',X:'X',Y:'Y',LB:'Left bumper',RB:'Right bumper',LT:'Left trigger',RT:'Right trigger',START:'Start',BACK:'Back',LS:'Left stick click',RS:'Right stick click',
  L_UP:'Move up',L_DOWN:'Move down',L_LEFT:'Move left',L_RIGHT:'Move right',R_UP:'Camera up',R_DOWN:'Camera down',R_LEFT:'Camera left',R_RIGHT:'Camera right',
  UP:'D-pad up',DOWN:'D-pad down',LEFT:'D-pad left',RIGHT:'D-pad right',
};
// By position on the keyboard (KeyboardEvent.code), so they work on every
// layout. I J K L lie like Y X A B do on the pad.
export const DEFAULT_BINDINGS={
  L_UP:['KeyW'],L_LEFT:['KeyA'],L_DOWN:['KeyS'],L_RIGHT:['KeyD'],
  R_UP:['KeyT'],R_LEFT:['KeyF'],R_DOWN:['KeyG'],R_RIGHT:['KeyH'],
  A:['Space','KeyK'],B:['KeyL','KeyB'],X:['KeyJ','KeyX'],Y:['KeyI','KeyY'],
  LB:['KeyQ'],RB:['KeyE'],LT:['ShiftLeft','KeyZ','Mouse2'],RT:['KeyR','KeyC','Mouse0'],
  LS:['Digit1'],RS:['KeyV','Mouse1'],START:['Enter'],BACK:['Tab','Backspace'],
  UP:['ArrowUp'],DOWN:['ArrowDown'],LEFT:['ArrowLeft'],RIGHT:['ArrowRight'],
};
const BINDINGS_KEY='render360.keybindings.v1';
export function loadBindings(storage=globalThis.localStorage){
  const merged=structuredClone(DEFAULT_BINDINGS);
  try{
    const saved=JSON.parse(storage?.getItem(BINDINGS_KEY)||'null');
    for(const action of Object.keys(merged))if(Array.isArray(saved?.[action]))merged[action]=saved[action].filter(c=>typeof c==='string').slice(0,4);
  }catch{}
  return merged;
}
export function saveBindings(bindings,storage=globalThis.localStorage){try{storage?.setItem(BINDINGS_KEY,JSON.stringify(bindings));}catch{}return bindings;}
export function resetBindings(storage=globalThis.localStorage){try{storage?.removeItem(BINDINGS_KEY);}catch{}return structuredClone(DEFAULT_BINDINGS);}
// Gives `code` to `action` alone (its first key); whatever had it loses it.
export function rebind(bindings,action,code){
  const next=structuredClone(bindings);
  for(const a of Object.keys(next))next[a]=next[a].filter(c=>c!==code);
  next[action]=[code,...next[action].slice(1)];
  return next;
}
const CODE_NAMES={Space:'Space',Enter:'Enter',Tab:'Tab',Backspace:'Backspace',ShiftLeft:'Left Shift',ShiftRight:'Right Shift',ArrowUp:'↑',ArrowDown:'↓',ArrowLeft:'←',ArrowRight:'→',Mouse0:'Left click',Mouse1:'Middle click',Mouse2:'Right click',Semicolon:';',Quote:"'",Comma:',',Period:'.',Slash:'/',BracketLeft:'[',BracketRight:']',Backslash:'\\',Minus:'-',Equal:'=',Backquote:'`'};
export const codeName=code=>CODE_NAMES[code]||String(code).replace(/^Key|^Digit/,'').replace(/^Numpad/,'Num ');

const clamp=v=>Math.max(-1,Math.min(1,v));
// Stick deflection without the pad's resting noise, full scale at the rim.
export function radialDeadzone(x,y,dead=.12,rim=.96){
  x=Number(x)||0;y=Number(y)||0;const d=Math.hypot(x,y);if(d<=dead)return [0,0];
  const s=Math.min(1,(d-dead)/(rim-dead))/d;return [clamp(x*s),clamp(y*s)];
}
// One browser Gamepad as pad state. Every current browser reports Xbox,
// PlayStation and Switch pads in the "standard" order.
export function readGamepad(gp){
  const keys=new Set(),value=i=>Number(gp?.buttons?.[i]?.value??(gp?.buttons?.[i]?.pressed?1:0))||0;
  PAD_KEYS.forEach((key,i)=>{if(gp?.buttons?.[i]?.pressed||(i===6||i===7)&&value(i)>.12)keys.add(key);});
  const a=gp?.axes||[];
  // Some non-standard pads put the D-pad on the last two axes.
  if(gp?.mapping!=='standard'&&a.length>=8){if(a[6]<-.5)keys.add('LEFT');if(a[6]>.5)keys.add('RIGHT');if(a[7]<-.5)keys.add('UP');if(a[7]>.5)keys.add('DOWN');}
  const [lx,ly]=radialDeadzone(a[0],a[1]),[rx,ry]=radialDeadzone(a[2],a[3]);
  return {keys,lt:value(6),rt:value(7),lx,ly,rx,ry,guide:!!gp?.buttons?.[16]?.pressed};
}
const blank=()=>({keys:new Set(),lt:0,rt:0,lx:0,ly:0,rx:0,ry:0});
export function mergePads(pads){
  const out=blank();
  for(const p of pads){
    if(!p)continue;
    for(const k of p.keys)out.keys.add(k);
    out.lt=Math.max(out.lt,p.lt||0);out.rt=Math.max(out.rt,p.rt||0);
    if(Math.hypot(p.lx,p.ly)>Math.hypot(out.lx,out.ly)){out.lx=p.lx;out.ly=p.ly;}
    if(Math.hypot(p.rx,p.ry)>Math.hypot(out.rx,out.ry)){out.rx=p.rx;out.ry=p.ry;}
  }
  if(out.keys.has('LT')&&!out.lt)out.lt=1;
  if(out.keys.has('RT')&&!out.rt)out.rt=1;
  return out;
}
// Held keys as pad state.
export function readKeys(held,bindings){
  const p=blank(),on=action=>bindings[action]?.some(code=>held.has(code));
  for(const key of PAD_KEYS)if(on(key))p.keys.add(key);
  const axis=(minus,plus)=>(on(plus)?1:0)-(on(minus)?1:0);
  const stick=(x,y)=>{const d=Math.hypot(x,y)||1;return d>1?[x/d,y/d]:[x,y];};
  [p.lx,p.ly]=stick(axis('L_LEFT','L_RIGHT'),axis('L_UP','L_DOWN'));
  [p.rx,p.ry]=stick(axis('R_LEFT','R_RIGHT'),axis('R_UP','R_DOWN'));
  return p;
}
// Mouse movement as a camera stick: the stick follows the mouse's speed, from
// the edge of the games' own dead zone (about a quarter) up.
export class MouseLook{
  constructor(){this.dx=0;this.dy=0;this.x=0;this.y=0;}
  move(dx,dy){this.dx+=dx;this.dy+=dy;}
  reset(){this.dx=this.dy=this.x=this.y=0;}
  sample(ms,sensitivity=1){
    const t=Math.max(4,Math.min(50,ms)),vx=this.dx/t*sensitivity,vy=this.dy/t*sensitivity;this.dx=this.dy=0;
    this.x=this.x*.45+vx*.55;this.y=this.y*.45+vy*.55;
    const speed=Math.hypot(this.x,this.y);
    if(speed<.02){this.x=this.y=0;return [0,0];}
    const s=Math.min(1,.26+speed*.55)/speed;return [clamp(this.x*s),clamp(this.y*s)];
  }
}

// Which controls the page shows. Touch controls belong to touch screens: they
// appear where the main pointer is a finger, or once one touches the game,
// and go away when a controller, keyboard or mouse takes over.
export function firstInputMode(env=globalThis){
  const query=q=>{try{return !!env.matchMedia?.(q)?.matches;}catch{return false;}};
  if(query('(pointer: coarse)'))return 'touch';
  if(query('(pointer: fine)'))return 'keyboard';
  return Number(env.navigator?.maxTouchPoints||0)>0?'touch':'keyboard';
}

export function installGameInput({runtime,getState,getSettings,onPause,onResume,doc=globalThis.document}){
  const view=doc.getElementById('runtimeView'),layer=doc.getElementById('controllerLayer');
  const touch=blank(),mouse=new MouseLook(),held=new Set();
  let bindings=loadBindings(),mode=firstInputMode(),pads=[],lastKeys=new Set(),lastAxes='',lastFrame=0,locked=false,capture=null,guideHeld=false,toastTimer=0;
  const playing=()=>['RUNNING','BOOTING_GAME'].includes(getState());
  const pcGame=()=>layer?.dataset.platform==='pc';
  const settings=()=>getSettings()||{};

  const applyMode=()=>{
    const wanted=settings().touchControls||'auto';
    doc.body.dataset.touchControls=wanted==='always'||(wanted==='auto'&&mode==='touch')?'on':'off';
    doc.body.dataset.input=mode;
  };
  const setMode=next=>{if(next===mode)return;mode=next;if(next!=='touch')releaseTouch();applyMode();};
  const toast=(text,ms=3500)=>{
    let el=doc.getElementById('inputToast');
    if(!el){el=doc.createElement('div');el.id='inputToast';el.className='input-toast';el.setAttribute('role','status');view?.append(el);}
    el.textContent=text;el.classList.add('shown');clearTimeout(toastTimer);toastTimer=setTimeout(()=>el.classList.remove('shown'),ms);
  };

  function publish(){
    const own=mergePads([touch,readKeys(held,bindings),{...blank(),rx:mouse.outX||0,ry:mouse.outY||0},pads[0]]);
    // Edges go through the runtime, which also feeds PC-port games.
    for(const key of PAD_KEYS){const now=own.keys.has(key);if(now!==lastKeys.has(key))runtime.setKey(key,now);}
    lastKeys=own.keys;
    const axes=[own.lx,own.ly,own.rx,own.ry].map(v=>v.toFixed(3)).join();
    if(axes!==lastAxes){lastAxes=axes;runtime.setAnalog(own.lx,own.ly,own.rx,own.ry);}
    const g=(globalThis.render360GuestInput??={keys:new Set(),lx:0,ly:0,rx:0,ry:0});
    g.lt=own.lt;g.rt=own.rt;g.pads=pads.slice(1,4);
  }
  function releaseAll(){held.clear();mouse.reset();mouse.outX=mouse.outY=0;releaseTouch();pads=[];publish();}

  // --- Keyboard and mouse ----------------------------------------------------
  const typing=e=>/^(INPUT|SELECT|TEXTAREA)$/.test(e.target?.tagName||'')||e.target?.isContentEditable;
  const bound=code=>Object.values(bindings).some(list=>list.includes(code));
  addEventListener('keydown',e=>{
    if(capture){e.preventDefault();e.stopPropagation();const done=capture;capture=null;done(e.code==='Escape'?null:e.code);return;}
    if(typing(e)||e.metaKey||e.ctrlKey||e.altKey)return;
    if(e.code==='Escape'){if(e.repeat)return;if(getState()==='PAUSED'){e.preventDefault();onResume();}else if(playing()){e.preventDefault();onPause();}return;}
    if(!playing()||!bound(e.code))return;
    e.preventDefault();if(e.repeat)return;
    setMode('keyboard');held.add(e.code);publish();
  },true);
  addEventListener('keyup',e=>{if(held.delete(e.code)){if(playing())e.preventDefault();publish();}},true);
  addEventListener('blur',releaseAll);
  // Click the game to steer the camera with the mouse; Escape lets it go.
  const lockTarget=view;
  view?.addEventListener('pointerdown',e=>{
    if(e.pointerType!=='mouse'||!playing()||pcGame()||e.target.closest?.('.controller-layer .control,.stick,.dpad,button,dialog,[role=dialog]'))return;
    setMode('keyboard');
    if(settings().mouseLook===false)return;
    if(!locked){e.preventDefault();try{const p=lockTarget.requestPointerLock?.();p?.catch?.(()=>{});}catch{}}
  });
  doc.addEventListener('pointerlockchange',()=>{
    locked=doc.pointerLockElement===lockTarget;
    if(locked)toast('Mouse moves the camera · Esc releases it');
    else{for(const c of ['Mouse0','Mouse1','Mouse2'])held.delete(c);mouse.reset();mouse.outX=mouse.outY=0;publish();}
  });
  addEventListener('mousemove',e=>{if(locked&&playing()){mouse.move(e.movementX||0,(settings().mouseInvertY?-1:1)*(e.movementY||0));}});
  addEventListener('mousedown',e=>{if(locked&&playing()){e.preventDefault();held.add(`Mouse${e.button}`);publish();}});
  addEventListener('mouseup',e=>{if(held.delete(`Mouse${e.button}`))publish();});
  view?.addEventListener('contextmenu',e=>e.preventDefault());

  // --- Touch overlay -----------------------------------------------------------
  // Every finger is followed on its own; it may slide from button to button.
  const fingers=new Map();
  const SLIDE='[data-key]';
  function releaseTouch(){
    for(const f of fingers.values())f.end?.();fingers.clear();
    touch.keys.clear();touch.lx=touch.ly=touch.rx=touch.ry=0;
    layer?.querySelectorAll('.pressed').forEach(el=>el.classList.remove('pressed'));
  }
  const refreshButtons=()=>{
    touch.keys.clear();const pressed=new Set();
    for(const f of fingers.values()){if(f.button){pressed.add(f.button);touch.keys.add(f.button.dataset.key);}for(const k of f.keys||[])touch.keys.add(k);}
    layer.querySelectorAll('[data-key]').forEach(b=>b.classList.toggle('pressed',pressed.has(b)));
    const pad=layer.querySelector('.dpad');
    if(pad)for(const k of ['UP','DOWN','LEFT','RIGHT'])pad.classList.toggle(`is-${k.toLowerCase()}`,touch.keys.has(k));
    publish();
  };
  // The button under a finger, or the nearest one it almost hit.
  const buttonAt=(x,y,slack=14)=>{
    let best=null,bestD=slack;
    for(const b of layer.querySelectorAll(SLIDE)){
      const r=b.getBoundingClientRect();if(!r.width)continue;
      const d=Math.hypot(Math.max(r.left-x,0,x-r.right),Math.max(r.top-y,0,y-r.bottom));
      if(d<bestD||d===0&&bestD!==0){best=b;bestD=d;}
    }
    return best;
  };
  const stickFinger=(zone,side)=>{
    const knob=zone.querySelector('.stick-knob');zone.classList.add('held');
    const set=(x,y)=>{if(side==='left'){touch.lx=x;touch.ly=y;}else{touch.rx=x;touch.ry=y;}publish();};
    return {
      move(x,y){
        const r=zone.getBoundingClientRect(),max=Math.min(r.width,r.height)*.42;
        const dx=x-(r.left+r.width/2),dy=y-(r.top+r.height/2),d=Math.hypot(dx,dy)||1,s=Math.min(1,max/d);
        if(knob)knob.style.transform=`translate(${dx*s}px,${dy*s}px)`;
        set(...radialDeadzone(dx*s/max,dy*s/max,.1,1));
      },
      end(){zone.classList.remove('held');if(knob)knob.style.transform='';set(0,0);},
    };
  };
  const dpadFinger=zone=>({
    keys:[],
    move(x,y){
      const r=zone.getBoundingClientRect(),dx=x-(r.left+r.width/2),dy=y-(r.top+r.height/2),d=Math.hypot(dx,dy);
      this.keys=[];
      if(d>r.width*.1){const ax=Math.abs(dx)/d,ay=Math.abs(dy)/d;if(ax>.4)this.keys.push(dx<0?'LEFT':'RIGHT');if(ay>.4)this.keys.push(dy<0?'UP':'DOWN');}
      refreshButtons();
    },
    end(){this.keys=[];refreshButtons();},
  });
  // A drag that starts on the bare right half of the screen turns the camera.
  const swipeFinger=(x0,y0)=>{
    let x=x0,y=y0;
    return {move(nx,ny){swipe.move((nx-x)*1.6,(ny-y)*1.6);x=nx;y=ny;},end(){swipe.reset();touch.rx=touch.ry=0;}};
  };
  const swipe=new MouseLook();
  const onDown=e=>{
    if(e.pointerType==='mouse'&&doc.body.dataset.touchControls!=='on')return;
    if(e.pointerType==='touch'||e.pointerType==='pen')setMode('touch');
    if(!playing())return;
    const zone=e.target.closest?.('#leftStick,#rightStick,.dpad');
    let finger=null;
    if(zone?.id==='leftStick'||zone?.id==='rightStick')finger=stickFinger(zone,zone.id==='leftStick'?'left':'right');
    else if(zone)finger=dpadFinger(zone);
    else if(e.target.closest?.('#pauseButton,.input-toast,[role=dialog]'))return;
    else{
      const button=buttonAt(e.clientX,e.clientY,e.target.closest?.('[data-key]')?1:14);
      if(button)finger={button,move(x,y){const b=buttonAt(x,y,6);if(b!==this.button){this.button=b;refreshButtons();}},end(){this.button=null;refreshButtons();}};
      else if(e.pointerType!=='mouse'&&e.clientX>innerWidth/2&&!pcGame()&&[...fingers.values()].every(f=>!f.swipe))finger=Object.assign(swipeFinger(e.clientX,e.clientY),{swipe:true});
    }
    if(!finger)return;
    e.preventDefault();fingers.set(e.pointerId,finger);
    try{e.target.releasePointerCapture?.(e.pointerId);}catch{}
    if(finger.button){refreshButtons();try{navigator.vibrate?.(8);}catch{}}else finger.move(e.clientX,e.clientY);
  };
  const onMove=e=>{const f=fingers.get(e.pointerId);if(f){e.preventDefault();f.move(e.clientX,e.clientY);}};
  const onUp=e=>{const f=fingers.get(e.pointerId);if(!f)return;fingers.delete(e.pointerId);f.end();refreshButtons();};
  if(view&&layer){
    view.addEventListener('pointerdown',onDown);
    addEventListener('pointermove',onMove,{passive:false});addEventListener('pointerup',onUp);addEventListener('pointercancel',onUp);
    // Safari: no zoom, scrolling, magnifier or edge swipes over the game.
    for(const type of ['touchstart','touchmove'])view.addEventListener(type,e=>{if(playing()&&!e.target.closest?.('#pauseButton,[role=dialog],.sheet,.alert'))e.preventDefault();},{passive:false});
    for(const type of ['gesturestart','dblclick','selectstart'])view.addEventListener(type,e=>e.preventDefault());
  }

  // --- Controllers -------------------------------------------------------------
  const padName=gp=>String(gp?.id||'Controller').replace(/\s*\((?:STANDARD GAMEPAD\s*)?(?:Vendor|Product|STANDARD).*$/i,'').trim()||'Controller';
  addEventListener('gamepadconnected',e=>{if(settings().gamepadEnabled!==false)toast(`${padName(e.gamepad)} connected`);});
  addEventListener('gamepaddisconnected',e=>{pads=[];publish();toast(`${padName(e.gamepad)} disconnected`);if(playing()&&mode==='gamepad'){setMode(firstInputMode());onPause();}});
  const readPads=()=>{
    if(settings().gamepadEnabled===false)return [];
    let list=[];try{list=[...(navigator.getGamepads?.()||[])].filter(gp=>gp&&gp.connected!==false);}catch{}
    return list.slice(0,4).map(gp=>Object.assign(readGamepad(gp),{device:gp}));
  };
  // The motors the title asked for (XInputSetState), refreshed while they run.
  const motors=[0,0,0,0],motorAt=[0,0,0,0];
  const rumble=now=>{
    const read=globalThis.render360ModernTitle?.bootstrap?.exports?.r360_input_vibration;
    if(typeof read!=='function'||settings().controllerRumble===false)return;
    pads.forEach((pad,user)=>{
      const value=playing()?read(user)>>>0:0,actuator=pad.device?.vibrationActuator;
      if(!actuator||(value===motors[user]&&(!value||now-motorAt[user]<120)))return;
      motors[user]=value;motorAt[user]=now;
      try{
        if(!value)actuator.reset?.();
        else actuator.playEffect?.('dual-rumble',{duration:200,strongMagnitude:(value>>>16)/65535,weakMagnitude:(value&0xFFFF)/65535})?.catch?.(()=>{});
      }catch{}
    });
  };

  function frame(now){
    requestAnimationFrame(frame);
    const state=getState(),ms=lastFrame?now-lastFrame:16;lastFrame=now;
    if(!['RUNNING','BOOTING_GAME','PAUSED'].includes(state))return;
    pads=readPads();
    const active=pads.some(p=>p.keys.size||Math.hypot(p.lx,p.ly)>.3||Math.hypot(p.rx,p.ry)>.3),guide=pads.some(p=>p.guide);
    if(active)setMode('gamepad');
    if(guide&&!guideHeld){if(state==='PAUSED')onResume();else if(playing())onPause();}
    guideHeld=guide;
    if(state==='PAUSED'){rumble(now);return;}
    [mouse.outX,mouse.outY]=locked?mouse.sample(ms,Number(settings().mouseSensitivity)||1):[0,0];
    if([...fingers.values()].some(f=>f.swipe))[touch.rx,touch.ry]=swipe.sample(ms,1);
    publish();rumble(now);
  }
  requestAnimationFrame(frame);
  applyMode();
  for(const q of ['(pointer: coarse)','(pointer: fine)'])try{matchMedia(q).addEventListener('change',()=>{mode=firstInputMode();applyMode();});}catch{}

  return {
    get mode(){return mode;},get bindings(){return bindings;},
    applySettings:applyMode,
    releaseAll(){releaseAll();if(locked)doc.exitPointerLock?.();},
    // A short reminder when a game starts without a touch screen.
    announce(){if(mode==='keyboard')toast('WASD move · Space A · mouse or T F G H camera · Esc pause',7000);},
    setBindings(next){bindings=saveBindings(next);held.clear();publish();return bindings;},
    resetBindings(){bindings=resetBindings();held.clear();publish();return bindings;},
    captureKey(){return new Promise(resolve=>{capture=resolve;});},
    cancelCapture(){const done=capture;capture=null;done?.(null);},
  };
}
