(function () {
  'use strict';
  const $ = id => document.getElementById(id);
  let online = false, authenticated = false, selected = null, busy = false, scanning = false;
  let initialized = false, checkingStatus = false, switchNeedsRetry = false, wifiTransport = null;
  const wait = ms => new Promise(resolve => setTimeout(resolve, ms));
  async function api(path, body, timeoutMs=10000) {
    const opts = {cache:'no-store', credentials:'same-origin'};
    if (body !== undefined) { opts.method='POST'; opts.headers={'Content-Type':'application/json'}; opts.body=JSON.stringify(body); }
    const controller = new AbortController(), timer = setTimeout(()=>controller.abort(),timeoutMs);
    let r, d;
    try { r = await fetch(path, {...opts, signal:controller.signal}); d = await r.json().catch(e=>{ if(e.name==='AbortError')throw e; return null; }); }
    catch(e) { if(e.name==='AbortError') throw new Error('连接设备超时，请确认手机仍连接设备热点后重试'); throw e; }
    finally { clearTimeout(timer); }
    if (!r.ok || d?.ok === false) { const e = new Error(d?.error?.message || '操作失败'); e.status = r.status; throw e; }
    if (!d || typeof d!=='object' || Array.isArray(d)) throw new Error('设备回复未接收完整，请稍后重试');
    return d;
  }
  function show(id, visible) {
    const el=$(id);
    if (!visible) WzhEditorFocus.blurWithin(el);
    el.toggleAttribute('inert', !visible);
    el.classList.toggle('show', visible);
    el.setAttribute('aria-hidden', String(!visible));
  }
  function save(key, value) {
    try {
      if(value===null)sessionStorage.removeItem(key);
      else sessionStorage.setItem(key,value);
    } catch (e) { /* Storage may be disabled in a captive browser. */ }
  }
  function rememberJob(pending) {
    save('wzh_setup_pending',pending?JSON.stringify(pending):null);
    // Keep the setup page reachable if the device comes online during a reload.
    try { document.cookie='wzh_setup_job='+(pending?encodeURIComponent(pending.job):'')+
      '; Path=/setup; SameSite=Strict; Max-Age='+(pending?120:0); } catch(e) {}
  }
  function pendingJob() {
    try {
      const p=JSON.parse(sessionStorage.getItem('wzh_setup_pending'));
      if(p && /^[a-f0-9]{32}$/.test(p.job) && typeof p.ssid==='string' &&
        p.until>Date.now() && p.until<=Date.now()+120000)return p;
    } catch(e) {}
    return null;
  }
  let toastTimer;
  function toast(msg) {
    clearTimeout(toastTimer);
    $('toast').textContent=msg; $('toast').classList.add('show');
    toastTimer=setTimeout(()=>$('toast').classList.remove('show'),2500);
  }
  function loginFor(e) {
    if (!e || e.status !== 401) return false;
    location.href='/login?next=/setup';
    return true;
  }
  function ensureWifiTransport(net) {
    if(!wifiTransport)wifiTransport=(async()=>{
      return WzhNetworkTransport.select('wifi',{
        initial:net||await api('/api/status',undefined,3000),
        request:transport=>api('/api/network/transport',{transport},5000),
        read:timeout=>api('/api/status',undefined,timeout),
        progress:message=>{ $('scanMeta').textContent=message; }
      });
    })().finally(()=>{ wifiTransport=null; });
    return wifiTransport;
  }
  async function scan() {
    if (scanning||busy) return;
    scanning=true;
    $('scanBtn').disabled=true; $('scanBtn').classList.add('spin');
    $('scanMeta').textContent='正在扫描附近网络…';
    $('netEmpty').textContent='还没有发现附近的网络，请点击右上角刷新';
    $('netEmpty').hidden=true;
    const list=$('netList'), hadResults=list.childElementCount>0;
    list.setAttribute('aria-busy','true');
    try {
      // The firmware fills its scan cache asynchronously, so a single request
      // often returns the previous (empty) result. A scan can also briefly
      // switch the AP channel, so tolerate short fetch failures while the
      // phone rejoins and keep polling instead of abandoning the list.
      let aps=[], complete=false, answered=false, lastError=null;
      const scanDeadline=Date.now()+15000;
      while (!busy&&Date.now()<scanDeadline) {
        try {
          const d=await api('/scan',undefined,Math.min(3000,scanDeadline-Date.now()));
          answered=true; lastError=null;
          const records=d.aps||[];
          aps=records.filter(ap=>!(online&&ap.current));
          complete=d.fresh??(records.length>0);
          if (complete) break;
        } catch(e) {
          if(e.status) throw e;
          lastError=e;
        }
        const remaining=scanDeadline-Date.now();
        if (remaining>0) await wait(Math.min(700,remaining));
      }
      if(busy)return;
      if(!complete&&hadResults){
        $('scanMeta').textContent='暂未收到新结果，仍显示上次扫描';
        return;
      }
      // The current network already has its own card at the top of the page.
      const strength=ap=>ap.unavailable?'暂不可用':ap.rssi==null?'信号未知':ap.rssi>=-55?'信号很强':ap.rssi>=-67?'信号强':ap.rssi>=-75?'信号一般':'信号较弱';
      const bars=ap=>ap.rssi==null?0:ap.rssi>=-55?4:ap.rssi>=-67?3:ap.rssi>=-75?2:1;
      const rows=document.createDocumentFragment();
      for (const ap of aps) {
        const row=document.createElement('button'); row.type='button'; row.className='net-row';
        if (ap.band===5) row.classList.add('is-5g');
        const sig=document.createElement('span'); sig.className='net-sig'; sig.setAttribute('aria-hidden','true');
        const on=bars(ap);
        for (let i=0;i<4;i++){ const bar=document.createElement('i'); if(i<on) bar.className='on'; sig.append(bar); }
        const text=document.createElement('span'); text.className='net-copy';
        const title=document.createElement('b'); title.textContent=ap.ssid;
        if (ap.saved) { const tag=document.createElement('span'); tag.className='net-tag'; tag.textContent='已保存'; title.append(tag); }
        if (ap.auth != null && ap.auth !== 0) {
          const lock=document.createElementNS('http://www.w3.org/2000/svg','svg'); lock.setAttribute('class','ico'); lock.setAttribute('viewBox','0 0 24 24');
          const use=document.createElementNS('http://www.w3.org/2000/svg','use'); use.setAttribute('href','#i-lock'); lock.append(use); title.append(lock);
        }
        const sub=document.createElement('small'); sub.textContent=strength(ap);
        text.append(title,sub);
        const band=document.createElement('span'); band.className='net-band'; band.textContent=ap.band===5?'5G':ap.unavailable?'频段未知':'2.4G';
        const chev=document.createElementNS('http://www.w3.org/2000/svg','svg'); chev.setAttribute('class','chev'); chev.setAttribute('viewBox','0 0 24 24'); chev.setAttribute('fill','none'); chev.setAttribute('stroke','currentColor'); chev.setAttribute('stroke-width','1.9');
        const cu=document.createElementNS('http://www.w3.org/2000/svg','use'); cu.setAttribute('href','#i-chev'); chev.append(cu);
        row.append(sig,text,band,chev);
        row.addEventListener('click',()=>{
          selected=ap;
          const open=ap.auth===0;
          $('pwLayer').dataset.openNetwork=String(open);
          $('pwLayer').dataset.savedNetwork=String(!!ap.saved);
          $('pwTitle').textContent='连接到 '+ap.ssid;
          $('pwSsid').textContent=ap.ssid;
          $('pwSub').textContent=open?'这是开放网络，可直接连接':ap.saved?'可直接用已保存的密码连接。密码改了就在下方输入新密码。':'输入这个 Wi-Fi 的密码';
          $('pwInput').value='';
          $('pwInput').type='password';
          $('pwInput').placeholder=open?'无需密码':ap.saved?'留空使用已保存的密码':'请输入 Wi-Fi 密码';
          $('pwPeek').setAttribute('aria-label','显示密码');
          $('pwError').textContent='';
          show('pwLayer',true);
        });
        rows.append(row);
      }
      list.replaceChildren(rows);
      $('scanMeta').textContent=!complete&&aps.length?'暂未收到新结果，显示已知网络':aps.length+' 个网络';
      $('netEmpty').hidden=aps.length>0;
      if(complete&&!aps.length&&online)
        $('netEmpty').textContent='暂未发现其他网络，可以手动输入网络名称';
      if (!aps.length && !answered && lastError)
        $('netEmpty').textContent='扫描暂时中断，请确认手机仍连接设备热点后重试';
    } catch(e) {
      if(!loginFor(e)) {
        $('scanMeta').textContent=e.message;
        $('netEmpty').textContent='扫描失败，请确认手机仍连接设备热点后重试';
        $('netEmpty').hidden=hadResults;
      }
    }
    finally {
      scanning=false;
      list.setAttribute('aria-busy','false');
      $('scanBtn').disabled=busy; $('scanBtn').classList.remove('spin');
    }
  }
  async function waitForJob({job,until},progress,submitError) {
    const path='/api/setup/status?job='+encodeURIComponent(job);
    while(Date.now()<until) {
      let s;
      try { s=await api(path,undefined,Math.min(3000,until-Date.now())); }
      catch(e) {
        if(e.status===401)throw submitError||new Error('配网任务已结束，请重新选择网络');
        if(e.status===403)throw e;
        progress.textContent='手机与设备暂时断开，连回设备热点后会继续查询…';
      }
      if(s?.phase==='failed')throw new Error(s.error?.message||'连接失败');
      if(s?.phase==='connecting')progress.textContent='设备正在连接 Wi-Fi，请保持手机连接设备热点…';
      if(s?.phase==='online'&&s.net_state==='ONLINE'&&s.ctx){
        save('wzh_done',s.ctx);
        save('wzh_done_at',String(Date.now()));
        rememberJob(null);
        location.replace('/done');
        return;
      }
      await wait(Math.max(0,Math.min(750,until-Date.now())));
    }
    throw new Error('连接状态查询超时，请确认手机连接设备热点后重试');
  }
  async function connect(ssid,password,error,button,useSaved=false) {
    if (busy) { error.textContent='上一项连接还在进行，请稍候'; return; } if (!ssid || new TextEncoder().encode(ssid).length>32 || new TextEncoder().encode(password).length>64) { error.textContent='请检查网络名称和密码'; return; }
    WzhEditorFocus.blurWithin(button.closest('.layer'));
    busy=true; button.disabled=true; $('scanBtn').disabled=true;
    $('setupBanner').hidden=true;
    error.textContent='正在连接，请保持手机连接设备热点…';
    try {
      await ensureWifiTransport();
      let job=window.crypto?.getRandomValues ? Array.from(window.crypto.getRandomValues(new Uint8Array(16)),
        byte=>byte.toString(16).padStart(2,'0')).join('') : undefined;
      const until=Date.now()+120000;
      save('wzh_setup_ssid',ssid);
      if(job)rememberJob({job,ssid,until});
      let submitError;
      try {
        const r=await api('/submit',useSaved?{ssid,use_saved:true,job}:{ssid,password,job});
        job=r.job||job;
      } catch(e) {
        if(!job||e.status)throw e;
        submitError=e;
        error.textContent='连接暂时中断，正在查询配网进度…';
      }
      if(!job)throw new Error('设备未返回配网任务，请重试');
      const pending={job,ssid,until};
      rememberJob(pending);
      await waitForJob(pending,error,submitError);
    } catch(e) { rememberJob(null); if(!loginFor(e)) error.textContent=e.message; }
    finally { busy=false; button.disabled=false; $('scanBtn').disabled=scanning; }
  }
  $('pwConnect').onclick=()=>{
    if(!selected)return;
    const open=selected.auth===0;
    const password=open?'':$('pwInput').value;
    if(!open&&!selected.saved&&!password){
      $('pwError').textContent='请输入这个 Wi-Fi 的密码';
      return;
    }
    return connect(selected.ssid,password,$('pwError'),$('pwConnect'),!open&&selected.saved&&!password);
  };
  $('manualConnect').onclick=()=>connect($('manualSsid').value,$('manualPw').value,$('manualError'),$('manualConnect'));
  for (const [field, button] of [['pwInput','pwConnect'],['manualSsid','manualConnect'],['manualPw','manualConnect']]) {
    $(field).addEventListener('keydown', e=>{
      if (e.key==='Enter' && !e.isComposing) { e.preventDefault(); $(button).click(); }
    });
  }
  $('scanBtn').onclick=()=>{
    switchNeedsRetry=false;
    return refreshStatus(true);
  };
  $('manualSsidBtn').onclick=()=>show('manualLayer',true); $('setupBack').onclick=()=>location.href=authenticated?'/':'/login?next=/';
  document.querySelectorAll('[data-close]').forEach(b=>b.onclick=()=>{if(busy){toast('正在连接，请稍候');return;}show(b.dataset.close,false);});
  ['pw','manual'].forEach(prefix=>$(prefix+'Peek').onclick=()=>{
    const input=$(prefix==='pw'?'pwInput':'manualPw');
    input.type=input.type==='password'?'text':'password';
    $(prefix+'Peek').setAttribute('aria-label',input.type==='password'?'显示密码':'隐藏密码');
  });
  function showStartupNotice(s) { const el=$('startupNotice'); const text=s.startup_notice||''; el.textContent=text; el.hidden=!text; }
  async function refreshStatus(rescan=false) {
    if (document.hidden || checkingStatus || busy) return;
    checkingStatus = true;
    let switching = false;
    try {
      const status = await api('/api/status', undefined, 3000);
      showStartupNotice(status);
      const dinosaur = status.build === 'wzh-dinosaur';
      authenticated = status.authenticated??!!status.wifi?.connected;
      $('setupBack').hidden = !(authenticated||status.wifi?.connected||dinosaur);
      if(switchNeedsRetry&&(status.transport!=='wifi'||status.transport_switch?.state==='pending'))return;
      switching=dinosaur&&(status.transport!=='wifi'||status.transport_switch?.state==='pending');
      const network = !initialized||rescan ? await ensureWifiTransport(status) : status;
      switchNeedsRetry=false;
      online = !!network.wifi?.connected;
      authenticated = network.authenticated??online;
      const mode = online ? 'change' : network.saved_network ? 'offline' : 'first';
      $('setupPhone').dataset.mode = mode;
      $('setupBack').hidden = !(authenticated||online||dinosaur);
      $('currentNet').hidden = !online;
      $('currentSsid').textContent = network.wifi?.ssid || '--';
      $('currentSub').textContent = online ? '当前连接' : '离线';
      const copy = {
        change: {kicker:'CHANGE NETWORK · 更换网络', title:'换一个 Wi-Fi',
          sub:'选一个新的 2.4GHz 网络。连不上会自动回到现在的网络。', steps:['选网络','输密码','等待连接']},
        offline: {kicker:'RECONNECT · 重新联网', title:'重新连上 Wi-Fi',
          sub:'设备现在不在线。选一个网络重新连上，原来的凭据会保留。', steps:['选网络','输密码','等待连接']},
        first: {kicker:'FIRST CONNECTION · 第一次配网', title:'连上家里的 Wi-Fi',
          sub:'只支持 2.4GHz。选一个网络，输入密码就好。', steps:['连热点','选网络','输密码']}
      }[mode];
      $('setupKicker').textContent = copy.kicker;
      $('setupHeading').textContent = copy.title;
      $('setupSub').textContent = copy.sub;
      document.querySelectorAll('.setup-flow span').forEach((el, i) => {
        el.innerHTML = '<b>' + (i + 1) + '</b>' + (copy.steps[i] || '');
        el.classList.toggle('on', mode === 'first' ? i < 2 : i < 1);
      });
      const stepCount = document.querySelector('.step-count');
      if (stepCount) stepCount.textContent = (mode === 'first' ? '01' : '02') + ' / 03';
      if (window.PandaProduct) {
        PandaProduct.updateDeviceStatus(network);
      }
      const firstVisit=!initialized;
      initialized = true;
      if(firstVisit||rescan)await scan();
      if (firstVisit&&window.PandaGuide)
        PandaGuide.auto(mode === 'change' ? 'setupChange' : mode === 'offline' ? 'setupOffline' : 'setupFirst');
    } catch (e) {
      if (!loginFor(e)) {
        if(switching)switchNeedsRetry=true;
        $('scanMeta').textContent=switching?e.message:'正在恢复与设备的连接…';
        $('netEmpty').textContent=switching?'请保持手机连接设备热点，点击刷新可重试'
                                         :'请确认手机仍连接设备热点，也可以点击刷新';
        $('netEmpty').hidden=$('netList').childElementCount>0;
      }
    } finally {
      checkingStatus = false;
    }
  }
  async function start() {
    const pending=pendingJob();
    if(pending) {
      busy=true;
      $('scanBtn').disabled=$('manualSsidBtn').disabled=true;
      $('setupBanner').hidden=false;
      const progress=$('setupBannerText');
      progress.textContent='正在查询「'+pending.ssid+'」的连接进度…';
      try { await waitForJob(pending,progress); return; }
      catch(e) { rememberJob(null); progress.textContent=e.message; }
      finally { busy=false; $('scanBtn').disabled=$('manualSsidBtn').disabled=false; }
    }
    await refreshStatus();
  }
  window.addEventListener('pageshow',()=>refreshStatus());
  document.addEventListener('visibilitychange',()=>refreshStatus());
  setInterval(()=>{ if(!initialized||!$('startupNotice').hidden)refreshStatus(); },5000);
  start();
})();
