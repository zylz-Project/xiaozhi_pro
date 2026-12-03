/* Device-backed actions for the WZH detail page. */
(function(){
'use strict';
const $=s=>document.querySelector(s), $$=s=>Array.from(document.querySelectorAll(s));
const sleep=n=>new Promise(r=>setTimeout(r,n));
let catalog=[], current=null, working=false, statusBusy=false, statusTimer=0, lastStatus=null;
let voiceBusy=false, voiceRetry=0, catalogLoaded=false, refreshCatalog=true, statusPending=false;
let auditionPending=false, chatBusy=false, voiceJob=null, voiceAvailable=null, volumePending=null;
let volumeWriting=false, lastVolume=null, volumeRevision=0, statusLost=false;
let pendingChat=null, chatDeadline=0;
let voiceSignature='';
let transportRequest=false, transportProgress='', transportNotice='';
const products={'wzh-crawlpanda':'crawlPanda','wzh-tailredpanda':'redpanda','wzh-dinosaur':'dinosaur'};
async function api(path,body,options={}) {
 const {timeout=10000,...request}=options;
 const controller=new AbortController(),timer=setTimeout(()=>controller.abort(),timeout);
 try{
  const o={cache:'no-store',credentials:'same-origin',...request,signal:controller.signal};
  if(body!==undefined){o.method='POST';o.headers={'Content-Type':'application/json'};o.body=JSON.stringify(body);}
  const r=await fetch(path,o),d=await r.json().catch(e=>{if(e.name==='AbortError')throw e;return null;});
  if(!r.ok||d?.ok===false){const e=new Error(d?.error?.message||d?.error||'操作失败');e.status=r.status;throw e;}
  if(!d||typeof d!=='object'||Array.isArray(d))throw new Error('设备回复未接收完整，请稍后重试');
  return d;
 }catch(e){
  if(e.name==='AbortError'){const x=new Error('连接设备超时，请确认手机仍连接设备热点后重试');x.timeout=true;throw x;}
  if(e instanceof TypeError)throw new Error('手机暂时联系不上设备，请确认仍连接设备热点。');
  throw e;
 }finally{clearTimeout(timer);}
}
function toast(s){const p=$('.phone');if(p?.__toast)p.__toast(s);else alert(s);}
function loginFor(e){if(e&&e.status===401){location.href='/login?next=/';return true;}return false;}
function textIfChanged(el,value){value=String(value);if(el&&el.textContent!==value)el.textContent=value;}
function loadBrandMark(){
 const mark=$('.brand-mark[data-src]');
 if(!mark)return;
 mark.src=mark.dataset.src;
 mark.removeAttribute('data-src');
}
function networkOnline(s){
 if(s.transport_switch?.state==='pending'||s.transport==='probing')return false;
 if(typeof s.network_available==='boolean')return s.network_available;
 return (s.transport==='cellular'||(!s.transport&&s.cellular)
  ? !!s.cellular?.connected : !!s.wifi?.connected);
}
function chatActive(s){return !!s&&(s.conversation_recovering||['connecting','listening','speaking'].includes(s.state));}
function paintChat(s){
 const state=s?.state, intro=!!s?.conversation_intro, recovering=!!s?.conversation_recovering;
 const active=chatActive(s);
 const available=state==='idle'&&!statusLost&&!transportRequest&&networkOnline(s)&&!s.onboarding_blocked;
 const retry=available&&!active&&s.conversation_configured===false;
 const label=pendingChat==='retry'?'正在重新连接语音服务…':pendingChat==='start'?'正在发起对话…':pendingChat==='stop'?'正在结束对话…':
  chatBusy?'请稍候…':recovering||state==='connecting'?'取消连接':active?'结束对话':retry?'重新连接语音服务':'开始对话';
 const switching=transportRequest||s?.transport==='probing'||s?.transport_switch?.state==='pending';
 const wifiOffline=!!s&&!active&&!switching&&!statusLost&&
  (state==='idle'||state==='wifi_configuring')&&!networkOnline(s)&&
  (s.transport==='wifi'||(!s.transport&&!s.cellular));
 const hint=statusLost?'手机暂时联系不上设备，请确认仍连接设备热点。':!s?'正在读取设备状态…':recovering?'正在恢复对话连接，可以取消。':intro?'正在播放首次对话教程，播完就会开始聆听。':
  state==='connecting'?'正在连接对话服务…':
  switching?'正在准备网络连接…':
  wifiOffline?'我还没有连接网络。帮我连上网，就能聊天啦。':
  state==='activating'?'我在准备聊天，稍等一下哦。':
  state==='idle'&&s.onboarding_blocked?'设备正在完成开机教程。':
  state==='idle'&&!networkOnline(s)?(s.cellular_hint||'我还没有连接网络。帮我连上网，就能聊天啦。'):
  retry?'网络已连上，语音服务还没就绪。可以重新连接。':'';
 textIfChanged($('.cta-label'),label);
 $$('.sheet-main > .primary,.talk-cta,.float-assistant').forEach(b=>{
  b.disabled=chatBusy||!!pendingChat||(!active&&!available);
  b.setAttribute('aria-label',label);
 });
 const notice=$('#chatNotice');
 if(notice){
  textIfChanged(notice.querySelector('span')||notice,hint);
  const setup=notice.querySelector('a');
  if(setup)setup.hidden=!wifiOffline;
  notice.hidden=!hint;
 }
}
const motionPauseMessages={
 low_battery:'电量较低，动作已暂停，请先充电。',
 battery_initializing:'正在检查电池，稍后就能动起来。',
 free_fall:'动作已暂停，请把我放回平稳的地方。',
 chip_overheat:'温度较高，等我降温后再玩吧。',
 stopped_or_resting:'我正在休息，动作已暂停。',
 maintenance:'正在维护设备，动作暂时暂停。',
 shutdown:'正在关机，动作已停止。',
 motion_watchdog:'这次动作已停止保护机构，请检查关节周围是否有遮挡。',
 power_cooldown:'动作正在短暂休息。'
};
function paintDeviceReadings(s){
 const battery=s?.battery, b=battery?.available&&Number.isFinite(battery.percent)&&
  battery.percent>=0&&battery.percent<=100?battery.percent:null;
 const charging=b!==null&&battery.charging===true;
 const t=Number.isFinite(s?.temperature_c)?s.temperature_c.toFixed(1)+'°C':'--';
 const metrics=$$('.metrics .metric');
 textIfChanged(metrics[0].querySelector('b'),b===null?'--':b+'%');
 const chargingLabel=metrics[0].querySelector('em');
 chargingLabel.classList.toggle('is-charging',charging);
 textIfChanged(chargingLabel,charging?'充电中':'电池');
 textIfChanged(metrics[1].querySelector('b'),t);
 const dial=$('.battery-dial');
 dial.style.setProperty('--level',String(b??0));
 const batteryLabel=b===null?'电量暂不可用':'电量 '+b+'%'+(charging?'，充电中':'');
 if(dial.getAttribute('aria-label')!==batteryLabel)dial.setAttribute('aria-label',batteryLabel);
 $('.battery-bolt').toggleAttribute('hidden',!charging);
 textIfChanged($('.battery-core b'),b??'--');
 textIfChanged($('.battery-caption'),charging?'电量 · 充电中':'电量');
 const readouts=$$('.readout-copy b');
 textIfChanged(readouts[0],t);
 textIfChanged(readouts[1],Number.isFinite(s?.uptime_s)?Math.floor(s.uptime_s/60)+' 分钟':'--');

 const tr=s?.transport, pending=tr==='probing'||s?.transport_switch?.state==='pending';
 const cell=tr==='cellular'||(!tr&&!!s?.cellular), w=s?.wifi;
 const rssi=!pending&&!cell&&w?.connected&&Number.isFinite(w.rssi)&&w.rssi<0&&w.rssi>=-127?w.rssi:null;
 const bars=$('.signal-bars');
 bars.toggleAttribute('hidden',rssi===null);
 const count=rssi===null?0:1+Number(rssi>=-80)+Number(rssi>=-70)+Number(rssi>=-60);
 bars.querySelectorAll('i').forEach((bar,i)=>bar.classList.toggle('on',i<count));
 const name=pending?'检测网络':cell?'4G':w?.connected?w.ssid||'Wi-Fi':'--';
 const signal=!s?'暂未读到设备状态':pending?(tr==='probing'?'正在检测模块':'正在切换网络'):
  cell?(!s.cellular?.connected?'网络离线':s.cellular.server_connected?'服务端已连接':'网络已连接 · 服务端未连接'):
  w?.connected?(rssi===null?'已连接':rssi+' dBm'):'离线';
 textIfChanged($('[data-metric-band]'),s&&!pending&&!cell&&w?.connected?'Wi-Fi':'');
 $$('[data-metric-net],.net-name,.net-val,.more-state').forEach(e=>textIfChanged(e,name));
 $$('.net-sub,[data-metric-signal]').forEach(e=>textIfChanged(e,signal));
 const notice=$('#startupNotice'), hint=motionPauseMessages[s?.motion_pause_reason]||s?.startup_notice||'';
 textIfChanged(notice,hint);
 notice.toggleAttribute('hidden',!hint);
 textIfChanged($('.panel-device .panel-meta'),'实时');
}
function paint(s,readVolumeRevision){
 const state=s.state||'idle', labels={idle:'待机中',listening:'聆听中',speaking:'说话中',connecting:s.conversation_intro?'新手教程':'连接中',activating:'服务准备中',upgrading:'升级中',wifi_configuring:'配网中'};
 $$('.status-text,.sheet-state').forEach(e=>textIfChanged(e,s.conversation_recovering?'正在恢复对话':labels[state]||'设备忙'));
 const p=$('.phone');if(p.dataset.state!==state)p.dataset.state=state;
 paintChat(s);
 paintDeviceReadings(s);
 $$('[data-p-version]').forEach(e=>textIfChanged(e,s.version||'--'));
 renderTransportSwitch(s);
 if(!volumeWriting&&readVolumeRevision===volumeRevision&&s.audio?.volume!=null){lastVolume=s.audio.volume;paintVolume(lastVolume);}
 paintVoiceService();
}
async function status(){
 if(statusBusy||document.hidden)return;
 clearTimeout(statusTimer);
 statusBusy=true;
 const readVolumeRevision=volumeRevision;
 const confirming=pendingChat;
 try{
  const s=await api('/api/status',undefined,{timeout:confirming?3000:10000});
  const product=products[s.build];
  if(!product||typeof s.state!=='string'||typeof s.wifi?.connected!=='boolean')
   throw new Error('设备状态未接收完整');
  const builtFor=document.documentElement.dataset.buildProduct;
  if(builtFor&&builtFor!==product){
   const url=new URL(location.href);
   if(url.searchParams.get('_device')!==product){
    url.searchParams.set('_device',product);
    location.replace(url.href);
   }else{textIfChanged($('.status-text'),'请重新打开设备页面');}
   return;
  }
  window.PandaProduct?.updateDeviceStatus?.(s);
  if(lastStatus&&!networkOnline(lastStatus)&&networkOnline(s))refreshCatalog=true;
  if(lastStatus&&(lastStatus.transport!==s.transport||networkOnline(lastStatus)!==networkOnline(s)||
     lastStatus.cellular_hint!==s.cellular_hint||lastStatus.transport_switch?.id!==s.transport_switch?.id))
    transportNotice='';
  lastStatus=s;
  statusLost=false;
  if(confirming&&confirming===pendingChat){
   const confirmed=confirming==='retry'?(s.state==='activating'||s.conversation_configured===true):
    chatActive(s)===(confirming==='start');
   if(confirmed)pendingChat=null;
  }
  paint(s,readVolumeRevision);
  loadBrandMark();
  if(!auditionPending&&!chatBusy&&!confirming&&!pendingChat&&
     (refreshCatalog||!catalogLoaded)&&networkOnline(s)){
   refreshCatalog=false;
   voices(true);
  }
 }catch(e){
  if(!loginFor(e)){
   statusLost=true;
   $('#startupNotice').toggleAttribute('hidden',true);
   textIfChanged($('.panel-device .panel-meta'),lastStatus?'上次读数':'等待读数');
   paintChat(lastStatus);
   $$('.status-text,.sheet-state').forEach(el=>textIfChanged(el,'正在恢复连接…'));
   loadBrandMark();
  }
 }finally{
  statusBusy=false;
  if(pendingChat&&performance.now()>=chatDeadline){
   const message=pendingChat==='retry'?'暂未确认语音服务已就绪，请查看设备状态':
    '暂未确认设备已'+(pendingChat==='start'?'开始':'结束')+'对话，请查看设备状态';
   pendingChat=null;
   paintChat(lastStatus);
   toast(message);
  }
  if(statusPending){statusPending=false;status();}
  else if(!document.hidden)statusTimer=setTimeout(status,pendingChat?650:
   lastStatus?.state==='connecting'||lastStatus?.state==='activating'||lastStatus?.conversation_recovering||lastStatus?.transport_switch?.state==='pending'?1000:5000);
 }
}
function resumeStatus(){
 if(document.hidden)return;
 clearTimeout(statusTimer);
 refreshCatalog=true;
 if(statusBusy)statusPending=true;
 else status();
}
function paintVolume(volume,force=false){
 $$('.volume').forEach(slider=>{
  if(!force&&slider.matches(':active'))return;
  if(slider.value!==String(volume))slider.value=volume;
  if(slider.style.getPropertyValue('--val')!==slider.value+'%')
   slider.style.setProperty('--val',slider.value+'%');
  textIfChanged(slider.parentNode.querySelector('.volume-val'),slider.value);
 });
}
async function setVolume(volume){
 volumePending=volume;
 ++volumeRevision;
 if(volumeWriting)return;
 volumeWriting=true;
 try{
  while(volumePending!==null){
   const next=volumePending;
   volumePending=null;
   try{
    const result=await api('/api/user/volume',{volume:next});
    lastVolume=result.volume??next;
   }catch(e){
    if(loginFor(e)){volumePending=null;return;}
    if(volumePending===null){
     toast(e.message);
     if(lastVolume!==null)paintVolume(lastVolume,true);
     break;
    }
   }
  }
 }finally{
  ++volumeRevision;
  volumeWriting=false;
  if(lastVolume!==null)paintVolume(lastVolume);
 }
}
function paintVoiceService(){
 const notice=$('#voiceServiceNotice');
 const hint=lastStatus&&!networkOnline(lastStatus)?'设备联网后可以复刻和试听音色。':
  voiceAvailable===false?'音色服务尚未配置，原声仍可使用。':'';
 if(notice){textIfChanged(notice,hint);notice.hidden=!hint;}
}
function paintCapacity(n){n=Number(n)||0;const cap=document.querySelector('[data-sound-cap]');if(cap)cap.classList.toggle('is-full',n>=10);const num=document.querySelector('[data-cap-num]');if(num)num.textContent=n;const fill=document.querySelector('[data-cap-fill]');if(fill)fill.style.width=Math.max(0,Math.min(100,n*10))+'%';$$('[data-vm-count],[data-manage-count]').forEach(e=>e.textContent=n);}
function voiceRow(v){const row=document.createElement('div');row.className='vm-row'+(v.current?' on':'');const ava=document.createElement('span');ava.className='vm-row-avatar';ava.setAttribute('aria-hidden','true');ava.textContent=(v.name||'?').slice(0,1);const copy=document.createElement('div');copy.className='vm-row-copy';const name=document.createElement('b');name.textContent=v.name;const sub=document.createElement('small');sub.textContent=v.current?'正在使用':'我的音色';copy.append(name,sub);const acts=document.createElement('div');acts.className='vm-row-actions';const mk=(cls,label,act,icon)=>{const b=document.createElement('button');b.type='button';b.className=cls;b.dataset.voiceId=v.id;b.dataset.voiceAction=act;if(icon){b.setAttribute('aria-label',label+' '+v.name);b.innerHTML='<svg class="ico" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round"><use href="#i-'+icon+'"></use></svg>';}else{b.textContent=label;}return b;};acts.append(mk('vm-use','使用','select'),mk('vm-icon','试听','audition','play'),mk('vm-icon','重命名','rename','edit'),mk('vm-icon','删除','delete','trash'));row.append(ava,copy,acts);return row;}
async function voices(quiet=false){
 if(voiceBusy||auditionPending||document.hidden)return;
 clearTimeout(voiceRetry);
 voiceBusy=true;
 try{
  const d=await api('/api/user/voices');
  if(d.voice_management_busy)voiceRetry=setTimeout(()=>voices(quiet),1500);
  if(!Array.isArray(d.voices)||d.voices.some(v=>!v||typeof v.id!=='string'||typeof v.name!=='string'))return;
  voiceAvailable=d.has_key===false?false:true;
  paintVoiceService();
  catalogLoaded=true;
  const signature=JSON.stringify(d.voices);
  if(signature===voiceSignature)return;
  voiceSignature=signature;
  catalog=d.voices;current=catalog.find(v=>v.current)||null;const label=current?.name|| (d.has_key===false?'语音服务未配置':'暂无音色');$$('.voice-now,.voice-meta b,[data-vm-current]').forEach(e=>textIfChanged(e,label));
 const fixed=$('.fixed-track'), rail=$('.clone-rail'), list=$('[data-vm-list]');fixed.textContent='';rail.querySelectorAll('.clone-chip').forEach(e=>e.remove());list.textContent='';
 for(const v of catalog){const chip=document.createElement('button');chip.type='button';chip.className='voice-chip'+(v.builtin?'':' clone-chip')+(v.current?' on':'');chip.textContent=v.name;chip.dataset.voiceId=v.id;if(v.builtin)fixed.append(chip);else{rail.insertBefore(chip,rail.querySelector('[data-voice-add]'));list.append(voiceRow(v));}}
 const n=catalog.filter(v=>!v.builtin).length;paintCapacity(n);if(!quiet&&d.has_key===false&&!d.voice_management_busy)toast('外部语音服务未配置，可使用原声');
 }catch(e){if(!loginFor(e)&&!quiet)toast(e.message);}
 finally{voiceBusy=false;}
}
async function watchAudition(){
 for(let i=0;i<45;i++){
  await sleep(1000);
  const {phase}=await api('/api/user/voices/audition/status');
  if(phase==='playing')$('.now-voice')?.classList.add('auditioning');
  if(phase==='complete'){toast('试听结束');return;}
  if(phase==='cancelled'){toast('试听已取消');return;}
  if(phase==='failed')throw new Error('试听失败，请检查网络和语音服务');
 }
 toast('暂未收到试听结果');
}
async function audition(id){
 if(id==='xiaozhi-native'){toast('原声会在正常对话中播放');return;}
 if(auditionPending){toast('试听进行中，请稍候');return;}
 auditionPending=true;
 try{await api('/api/user/voices/audition',{id});}
 catch(e){auditionPending=false;throw e;}
 toast('正在准备试听');
 // Keep the conversation controls usable while this result is pending.
 watchAudition().catch(e=>{if(!loginFor(e))toast(e.message);}).finally(()=>{
  auditionPending=false;
  $('.now-voice')?.classList.remove('auditioning');
 });
}
async function action(act,id){
 if(act==='audition')return audition(id);
 const editing=act==='rename'||act==='delete';
 const name=editing?await WzhVoiceActions.confirmAction(act,catalog.find(v=>v.id===id)?.name||'该音色'):'';
 if(name===null)return;
 const label=act==='rename'?'保存名称':act==='delete'?'删除音色':'切换音色';
 const notice=$('[data-voice-operation-status]');
 const native=act==='select'&&id==='xiaozhi-native';
 textIfChanged(notice,`正在${label}…`);
 try{
  const result=await api('/api/user/voices/'+(native?'native':act),{id,name});
  if(!native)await WzhVoiceActions.waitForResult(api,'/api/user/voices/manage/status',result.request);
  refreshCatalog=true;
  await voices(true);
  textIfChanged(notice,`${label}成功`);
  toast(`${label}成功`);
 }catch(error){
  textIfChanged(notice,error.message);
  throw error;
 }
}
function voiceFailure(reason){
 return ({
  short:'有效人声不足 5 秒，请在安静处靠近设备重录。', config:'音色服务尚未配置。',
  auth:'音色服务账户授权异常，请联系管理员。',limit:'音色服务额度不足，请联系管理员。',
  voice_full:'音色已满，请先删除一个已有音色。',full:'音色已满，请先删除一个已有音色。',
  memory:'设备内存暂时不足，请稍后重试。',network:'音色服务连接失败，请检查网络后重试。',
  busy:'设备正忙，请稍后重试。', uncertain:'请求结果尚未确认，请先查看音色列表再重试。',
  save:'音色记录保存失败，请稍后重试。',prompt:'设备未能播放录音提示，请检查网络后重试。'
 })[reason]||'创建失败，请检查语音服务后重试。';
}
function paintVoiceJob(message=''){
 const job=voiceJob,recording=job?.kind==='record'&&job?.phase==='recording';
 const cancel=$('[data-cancel-audio]'),record=$('[data-record-puck]'),create=$('[data-create-audio]');
 if(message)textIfChanged($('[data-voice-operation]'),message);
 record.disabled=!!job;
 record.classList.toggle('is-recording',recording);
 if(job)create.disabled=true;
 else create.disabled=!$('[data-upload-panel]').hidden&&!$('#audio-file-input').files.length;
 textIfChanged(create,$('[data-upload-panel]').hidden?'开始设备录音':'上传并生成');
 cancel.disabled=!!job?.cancelRequested;
 textIfChanged(cancel,job?.kind==='record'?
  (job.phase==='processing'?'取消生成':'停止录音'):job?'关闭':'取消');
 if(recording){
  const elapsed=Math.min(20,Math.floor((Date.now()-job.recordedAt)/1000));
  textIfChanged($('[data-record-time]'),'00:'+String(elapsed).padStart(2,'0'));
  $('[data-record-progress]').style.width=elapsed*5+'%';
 }
}
async function cancelRecording(job){
 job.cancelRequested=true;
 paintVoiceJob('正在停止设备录音…');
 if(!job.request||job.cancelSent)return;
 job.cancelSent=true;
 try{await api('/api/user/voices/device-record/cancel',{request:job.request});}
 catch(e){
  job.cancelRequested=job.cancelSent=false;
  paintVoiceJob(e.message);
  if(!loginFor(e))toast(e.message);
 }
}
async function watchVoiceJob(job,path){
 const deadline=Date.now()+180000;
 let interrupted=false;
 while(Date.now()<deadline){
  await sleep(1000);
  let s;
  try{s=await api(path);}
  catch(e){
   if(e.status===401)throw e;
   if(!interrupted)paintVoiceJob('连接暂时中断，正在恢复进度…');
   interrupted=true;
   continue;
  }
  interrupted=false;
  if(job.kind==='upload'){
   const result=s.voice_operations?.find(operation=>operation.request===job.request)?.status;
   if(!result)continue;
   s={phase:result==='ok'?'done':result==='busy'?'working':result==='cancelled'?'cancelled':'failed',
      failure:result};
  }
  if(job.request && s.request && s.request!==job.request)
   throw new Error('已有其他录音任务，请查看音色列表。');
  if(s.phase==='success'||s.phase==='done')return '创建成功，已应用新音色。';
  if(s.phase==='cancelled')return '录音已停止。';
  if(s.phase==='failed')throw new Error(voiceFailure(s.failure||s.voice_management_status));
  if(s.phase==='recording'&&!job.recordedAt)job.recordedAt=Date.now();
  job.phase=s.phase;
  if(!job.cancelRequested)
   paintVoiceJob(({starting:'正在准备录音…',prompt:'请听设备提示，靠近设备说话。',
    recording:'设备正在录音，最多 20 秒。',processing:'正在生成音色…',working:'正在生成音色…'})[s.phase]);
 }
 return '仍未收到最终结果，请查看音色列表后再试。';
}
async function record(job,name){
 paintVoiceJob('正在启动设备录音…');
 $('[data-record-time]').textContent='00:00';
 $('[data-record-progress]').style.width='0%';
 const accepted=await api('/api/user/voices/device-record',{name});
 job.request=accepted.request;
 if(job.cancelRequested)await cancelRecording(job);
 return watchVoiceJob(job,'/api/user/voices/device-record/status');
}
async function upload(job,name){
 const file=$('#audio-file-input').files[0];
 if(!file)throw new Error('请选择录音');
 if(file.size>20*1024*1024)throw new Error('文件超过 20 MB');
 const Audio=window.AudioContext||window.webkitAudioContext;
 const Offline=window.OfflineAudioContext||window.webkitOfflineAudioContext;
 if(!Audio||!Offline)throw new Error('浏览器不支持音频处理');
 paintVoiceJob('正在处理手机里的音频…');
 const audio=new Audio();
 let decoded;
 try{decoded=await audio.decodeAudioData(await file.arrayBuffer());}
 finally{await audio.close();}
 if(decoded.duration<5||decoded.duration>20.05)throw new Error('录音需要 5–20 秒');
 const render=new Offline(1,Math.min(320000,Math.round(decoded.duration*16000)),16000);
 const source=render.createBufferSource();
 source.buffer=decoded;source.connect(render.destination);source.start();
 const samples=(await render.startRendering()).getChannelData(0);
 const pcm=new ArrayBuffer(samples.length*2),view=new DataView(pcm);
 samples.forEach((v,i)=>view.setInt16(i*2,Math.round(Math.max(-1,Math.min(1,v))*32767),true));
 paintVoiceJob('正在上传录音，请保持手机连接设备热点…');
 const accepted=await api('/api/user/voices/clone',undefined,{method:'POST',timeout:30000,
  headers:{'Content-Type':'application/octet-stream','X-Voice-Name':encodeURIComponent(name)},body:pcm});
 if(!Number.isInteger(accepted.request)||accepted.request<=0)
  throw new Error('暂未确认上传结果，请刷新音色列表确认。');
 job.request=accepted.request;
 return watchVoiceJob(job,'/api/user/voices/manage/status');
}
async function createVoice(kind){
 if(voiceJob){toast('正在处理上一段录音');return;}
 const name=$('[data-audio-name-input]').value.trim();
 if(!name){paintVoiceJob('请先输入音色名称。');return;}
 const job=voiceJob={kind};
 try{
  const message=await (kind==='upload'?upload(job,name):record(job,name));
  paintVoiceJob(message);toast(message);
  refreshCatalog=true;
  voices(true);
 }catch(e){
  if(!loginFor(e)){paintVoiceJob(e.message);toast(e.message);}
 }finally{
  voiceJob=null;
  paintVoiceJob();
 }
}
async function reset(){
 const input=$('[data-reset-input]'),button=$('[data-reset-confirm]'),status=$('[data-reset-status]');
 const confirm=input.value.trim();
 if(confirm!=='确定恢复出厂设置')return;
 const phases={checking:'正在检查设备和音色记录',clearing_local:'正在清理本地音色和教程进度',
  clearing_wifi:'正在清除 Wi-Fi 凭据',rebooting:'设备正在重启，请重新连接设备热点',failed:'恢复失败，请重试'};
 let accepted=false;
 input.disabled=button.disabled=true;
 status.textContent='正在启动恢复任务，请保持设备供电';
 try{
  await api('/api/user/factory-reset',{confirm});
  accepted=true;
  const deadline=Date.now()+240000;
  for(;Date.now()<deadline;){
   await sleep(1000);
   let s;
   try{s=await api('/api/user/factory-reset/status');}
   catch(e){
    if(e.status===401)throw e;
    textIfChanged(status,'设备连接暂时中断，正在继续查询恢复结果…');
    continue;
   }
   let message=s.error?.message||phases[s.phase]||'正在恢复';
   if(s.phase==='deleting_cloud')message=s.total>0?`正在删除云端音色（${s.current}/${s.total}）`:'正在检查云端音色';
   if(s.phase==='failed'&&s.current>0)message+=` 已删除 ${s.current}/${s.total} 个云端音色。`;
   if(s.phase==='idle'){message='设备已重新启动，请返回首页查看配网状态。';}
   textIfChanged(status,message);
   if(s.phase==='failed'){
    toast(message);
    return;
   }
   if(s.phase==='rebooting'||s.phase==='idle'){
    input.value='';
    toast(message);
    return;
   }
  }
  textIfChanged(status,'暂未收到恢复结果，请确认手机仍连接设备热点。');
 }catch(error){
  if(loginFor(error))return;
  if(!accepted){status.textContent=error.message;throw error;}
  status.textContent='设备连接中断，请重新连接设备热点查看结果';
  toast(status.textContent);
 }finally{
  input.disabled=false;
  button.disabled=input.value.trim()!=='确定恢复出厂设置';
 }
}
async function chat(){
 if(chatBusy||pendingChat||!lastStatus)return;
 const stop=chatActive(lastStatus);
 if(statusLost&&!stop)return;
 chatBusy=true;
 paintChat(lastStatus);
 try{
  const action=stop?'stop':lastStatus.conversation_configured===false?'retry':'start';
  await api('/api/user/chat/'+action,{});
  pendingChat=action;
  chatDeadline=performance.now()+6000;
 }catch(e){if(!loginFor(e))toast(e.message);}
 finally{
  chatBusy=false;paintChat(lastStatus);
  if(statusBusy)statusPending=true;
  else status();
 }
}
document.addEventListener('click',async e=>{
 if(e.target.closest('.lab-record,.lab-upload,[data-voice-add],[data-vm-new],[data-create-tab]')){
  if(voiceAvailable===false||(lastStatus&&!networkOnline(lastStatus))){
   e.preventDefault();e.stopImmediatePropagation();
   toast($('#voiceServiceNotice').textContent);
   return;
  }
  setTimeout(()=>{
   paintVoiceJob();
   textIfChanged($('[data-record-status]'),'使用设备麦克风，开始前请听提示。');
  },0);
  return;
 }
 const target=e.target.closest('button');if(!target)return;
 if(target.matches('.sheet-main > .primary,.talk-cta')){
  e.preventDefault();e.stopImmediatePropagation();
  await chat();
  return;
 }
 if(target.matches('[data-record-puck],[data-create-audio]')){
  e.preventDefault();e.stopImmediatePropagation();
  await createVoice($('[data-upload-panel]').hidden?'record':'upload');
  return;
 }
 if(target.matches('[data-cancel-audio]')&&voiceJob?.kind==='record'){
  e.preventDefault();e.stopImmediatePropagation();
  await cancelRecording(voiceJob);
  return;
 }
 let task=null;
 if(target.matches('.manual-ribbon'))task=()=>location.href='/manual';
 else if(target.matches('.net-change'))task=()=>{location.href='/setup?from=device';};
 else if(target.matches('.voice-try,.listen-mini,[data-vm-audition]'))task=()=>current?action('audition',current.id):Promise.reject(new Error('没有可试听的音色'));
 else if(target.dataset.voiceId)task=()=>action(target.dataset.voiceAction||'select',target.dataset.voiceId);
 else if(target.matches('[data-reset-confirm]'))task=reset;
 if(!task)return;e.preventDefault();e.stopImmediatePropagation();if(working){toast('设备正在处理，请稍候');return;}working=true;try{await task();}catch(err){if(!loginFor(err))toast(err.message||'操作失败');}finally{working=false;}
},true);
document.addEventListener('change',e=>{
 if(e.target.matches('#audio-file-input')){
  const file=e.target.files[0],panel=$('[data-upload-panel]');
  $('[data-audio-file]').textContent=file?.name||'点击选择音频文件';
  panel.classList.toggle('has-file',!!file);
  if(!panel.hidden)$('[data-create-audio]').disabled=!file||!!voiceJob;
  const name=$('[data-audio-name-input]');
  if(file&&(!name.value||name.value==='我的音色')){
   name.value=file.name.replace(/\.[^.]+$/,'').slice(0,8)||'我的音色';
  }
 }else if(e.target.matches('.volume')){
  setVolume(Number(e.target.value));
 }
},true);
document.addEventListener('DOMContentLoaded',()=>{
  // Clear prototype sample values before reading the device. Never expose demo data as telemetry.
  $$('.metrics .metric b,.battery-core b,.readout-copy b,.net-name,.net-val,[data-metric-net],.voice-now,.voice-meta b,[data-vm-current]').forEach(e=>e.textContent='--');
  $$('.clone-chip').forEach(e=>e.remove());
  const list=$('[data-vm-list]'); if(list) list.textContent='';
  const track=$('.fixed-track'); if(track) track.textContent='';
  const trim=$('.audio-trim'); if(trim) trim.hidden=true; // The upload API accepts the complete 5–20 s clip.
  textIfChanged($('.status-text'),'正在连接设备…');
 paintChat(null);
  status();
  window.addEventListener('pageshow',event=>{if(event.persisted)resumeStatus();});
 document.addEventListener('visibilitychange',()=>{
  if(document.hidden){clearTimeout(statusTimer);clearTimeout(voiceRetry);}
  else resumeStatus();
 });
});
// Dinosaur only: runtime 4G/Wi-Fi transport switch, rendered from /api/status.
function renderTransportSwitch(s){
  const box=$('#transportSwitch');if(!box)return;
  const probing=s.transport==='probing', job=s.transport_switch, pending=job?.state==='pending';
  if(!probing&&!s.transport_switchable){box.hidden=true;return;}
  box.hidden=false;
  const offlineCell=s.transport==='cellular'&&!networkOnline(s)&&!pending;
  const notice=transportNotice||(job?.state==='failed'?(job.message||'网络切换失败，可重试'):'');
  const offlineHint=notice?notice+'。可点 4G 重新检测':
    (s.cellular_hint?s.cellular_hint+'。':'4G 未联网，')+'可点 4G 重新检测或切到 Wi-Fi';
  const hint=transportProgress||(pending?'正在切换到 '+WzhNetworkTransport.label(job.target)+'…':
    probing?'正在选择联网通道…':offlineCell?offlineHint:notice||'切换会断开当前连接并重新联网');
  textIfChanged(box.querySelector('.ts-hint'),hint);
  const btns=box.querySelectorAll('.ts-btn');
  btns.forEach(b=>{
    const target=b.dataset.transport, active=s.transport===target;
    const recheck=active&&offlineCell;
    b.classList.toggle('on',active);
    b.setAttribute('aria-pressed',String(active));
    b.disabled=transportRequest||pending||probing||(active&&!recheck);
    b.onclick=async()=>{
      if(working||transportRequest){toast('设备正在处理，请稍候');return;}
      transportRequest=true;
      transportNotice='';
      renderTransportSwitch(s);
      paintChat(s);
      try{
        const net=await WzhNetworkTransport.select(target,{
          initial:s,
          recheck,
          request:transport=>api('/api/network/transport',{transport},{timeout:5000}),
          read:timeout=>api('/api/status',undefined,{timeout}),
          progress:message=>{
            transportProgress=message;
            renderTransportSwitch(lastStatus||s);
          }
        });
        transportNotice=recheck?(networkOnline(net)?'4G 已联网':'已请求重新检测 4G'):
          '已切到 '+WzhNetworkTransport.label(target)+(networkOnline(net)?'':'，等待联网');
        lastStatus=net;
      }catch(e){
        if(!loginFor(e))transportNotice=e.message;
      }finally{
        transportRequest=false;
        transportProgress='';
        renderTransportSwitch(lastStatus||s);
        paintChat(lastStatus||s);
        if(statusBusy)statusPending=true;
        else status();
      }
    };
  });
}
})();
