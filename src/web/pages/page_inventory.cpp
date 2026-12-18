#include "web/pages/page_inventory.h"

#include <Arduino.h>
#include <WebServer.h>
#include <SD.h>
#include <uri/UriBraces.h>
#include <esp_heap_caps.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "app/app_state.h"
#include "app/deferred_actions.h"
#include "hardware/local_storage_hw.h"
#include "hardware/local_wipe.h"
#include "hardware/sd_logger.h"
#include "services/backend.h"
#include "services/backend_profiles.h"
#include "services/spoolman_api.h"
#include "services/local_archive.h"
#include "services/local_export.h"
#include "services/local_spoolman_json.h"
#include "services/prefs_store.h"
#include "services/spool_link_rules.h"
#include "web/web_access.h"
#include "web/web_shell.h"
// Last on purpose: T() is a macro, see page_backend.cpp.
#include "lang.h"

#define INV_PAGE_BUF 4096u
#define INV_IMPORT_MAX (4u * 1024u * 1024u)

static File s_imp_file;
static bool s_imp_file_ok = false;
static size_t s_imp_len = 0;
static bool s_imp_refused = false;
static bool s_imp_failed = false;
static char s_imp_err[64] = "";
static bool s_imp_ok = false;

static void closeInventoryImport(bool remove_it) {
  if (s_imp_file_ok) { s_imp_file.close(); s_imp_file_ok = false; }
  if (remove_it) SD.remove(LS_IMPORT_TMP_PATH);
}

static const char* label() { return T(STR_W_NAV_INVENTORY); }
static bool applies() { return backendProfileIsLocal(); }

static char* pageBuf() {
  static char* buf = nullptr;
  if (!buf) buf = (char*)heap_caps_malloc(INV_PAGE_BUF, MALLOC_CAP_SPIRAM);
  return buf;
}

static char* respBuf() {
  static char* buf = nullptr;
  if (!buf) buf = (char*)heap_caps_malloc(8192, MALLOC_CAP_SPIRAM);
  return buf;
}

static void sendSpoolObj(WebServer& srv, const LsStore* st, const LsSpoolRec& s, bool* first) {
  char* buf = pageBuf();
  if (!buf) return;
  Jw w;
  jwInit(&w, buf, INV_PAGE_BUF);
  LsFilamentRec f = {};
  LsVendorRec v = {};
  const int fs = lsStoreFindFilamentById(st, s.filament_id);
  if (fs >= 0) (void)lsStoreGetFilament(st, fs, f);
  if (f.id) {
    const int vs = lsStoreFindVendorById(st, f.vendor_id);
    if (vs >= 0) (void)lsStoreGetVendor(st, vs, v);
  }
  jwSpool(&w, s, f.id ? &f : nullptr, v.id ? &v : nullptr, nullptr);
  if (!w.ok) return;
  if (!*first) srv.sendContent(",");
  *first = false;
  srv.sendContent(buf, w.pos);
}

static void streamSpools(WebServer& srv, const LsStore* st) {
  char head[160];
  snprintf(head, sizeof(head),
           "{\"format_version\":%u,\"inventory_id\":\"%s\",\"seq\":%u,\"spools\":[",
           (unsigned)LS_FORMAT_VERSION, st->inventory_id, (unsigned)st->seq);
  srv.sendContent(head);
  bool first = true;
  for (uint32_t i = 0; i < LS_MAX_ACTIVE_SPOOLS; i++) {
    LsSpoolRec s;
    if (lsStoreGetSpool(st, (int)i, s) != LS_OK) continue;
    sendSpoolObj(srv, st, s, &first);
  }
  const LsArchiveIndex* arch = localInventoryArchive();
  LsStorage* dev = localInventoryDev();
  if (arch && dev) {
    char* buf = pageBuf();
    for (uint32_t i = 0; buf && i < arch->count; i++) {
      LsSpoolRec sp; LsFilamentRec fil; LsVendorRec ven;
      if (lsStorageArchiveRead(dev, i, sp, fil, ven) != LS_OK) continue;
      Jw w;
      jwInit(&w, buf, INV_PAGE_BUF);
      sp.archived = 1;
      jwSpool(&w, sp, fil.id ? &fil : nullptr, ven.id ? &ven : nullptr, nullptr);
      if (!w.ok) continue;
      if (!first) srv.sendContent(",");
      first = false;
      srv.sendContent(buf, w.pos);
    }
  }
  srv.sendContent("]}");
  srv.sendContent("");
}

static bool webExportSink(void* ctx, const char* data, size_t len) {
  WebServer* srv = (WebServer*)ctx;
  srv->sendContent(data, len);
  return true;
}

static String body() {
  String h;
  h.reserve(4600);
  h += F("<div class='grid'><div class='card wide'><h2>");
  h += T(STR_W_NAV_INVENTORY);
  h += F("</h2><p class='hint' id='iv-n'></p>"
         "<div class='inrow'><input id='iv-q' type='text' spellcheck='false' placeholder='");
  h += T(STR_W_INV_SEARCH);
  h += F("'><select id='iv-f'><option value='active'>");
  h += T(STR_W_INV_ACTIVE);
  h += F("</option><option value='archived'>");
  h += T(STR_W_INV_ARCHIVED);
  h += F("</option><option value='all'>");
  h += T(STR_W_INV_ALL);
  h += F("</option></select><select id='iv-s'><option value='id_desc'># &darr;</option>"
         "<option value='id_asc'># &uarr;</option>"
         "<option value='name'>A-Z</option><option value='weight'>g</option></select>"
         "<button class='quiet' id='iv-r' data-ic='rf'></button></div>"
         "<span class='msg' id='iv-m'></span>"
         "<p class='note' id='iv-b'></p>"
         "<a class='go' id='iv-d' href='/api/inventory/export' download='inventory.json'></a> "
         "<button class='quiet' id='iv-sp' type='button' data-ic='dl'>");
  h += T(STR_W_INV_SPOOLY);
  h += F("</button>"
         "<p class='note' id='iv-o'></p>"
         "<div class='field'><label>");
  h += T(STR_W_INV_BASE);
  h += F("</label><div class='inrow'><input id='iv-base' type='text' maxlength='79' spellcheck='false'>"
         "<button class='quiet' id='iv-bs'>");
  h += T(STR_W_SAVE);
  h += F("</button><span class='msg' id='iv-bm'></span></div><span class='hint'>");
  h += T(STR_W_INV_BASE_HINT);
  h += F("</span></div></div>"
         "<div class='card wide'><div id='iv-l'><p class='hint'>");
  h += T(STR_W_LOADING);
  h += F("</p></div></div><div class='card wide'><h2>");
  h += T(STR_W_INV_HISTORY);
  h += F("</h2><div id='iv-h'><p class='hint'>");
  h += T(STR_W_LOADING);
  h += F("</p></div></div><div class='card wide'><h2>");
  h += T(STR_W_INV_STATE);
  h += F("</h2><p class='note' id='iv-st'></p>");
  if (webGateOpen(GATE_MAINT)) {
    h += F("<div class='inrow'><input id='iv-imp-f' type='file' accept='.json' style='display:none'>"
           "<button class='quiet' id='iv-imp' data-ic='up'>");
    h += T(STR_W_INV_IMPORT);
    h += F("</button><span class='msg' id='iv-im'></span></div>"
           "<div class='inrow' id='iv-slots'><span class='hint'>");
    h += T(STR_W_INV_SLOTS);
    h += F(":</span><span class='msg' id='iv-sm'></span></div>"
           "<div class='inrow'><a class='go' href='/logs'>");
    h += T(STR_W_NAV_LOGS);
    h += F("</a><button class='quiet' id='iv-rep'>");
    h += T(STR_W_INV_REPORT);
    h += F("</button><button class='danger' id='iv-wipe' data-ic='rm'>");
    h += T(STR_W_INV_WIPE);
    h += F("</button></div>");
  }
  h += F("</div></div><script>");
  h += webShellJsStrings();
  h += F("const IM={arch:");  h += jsStr(T(STR_W_INV_ARCHIVE));
  h += F(",unarch:"); h += jsStr(T(STR_W_INV_UNARCHIVE));
  h += F(",del:");    h += jsStr(T(STR_W_INV_DELETE));
  h += F(",edit:");   h += jsStr(T(STR_W_INV_EDIT));
  h += F(",save:");   h += jsStr(T(STR_W_SAVE));
  h += F(",conf:");   h += jsStr(T(STR_W_INV_CONFLICT));
  h += F(",near:");   h += jsStr(T(STR_W_INV_NEAR_FULL));
  h += F(",last:");   h += jsStr(T(STR_W_INV_LAST_BACKUP));
  h += F(",never:");  h += jsStr(T(STR_W_INV_NEVER));
  h += F(",old:");    h += jsStr(T(STR_W_INV_OLD));
  h += F(",dl:");     h += jsStr(T(STR_W_INV_DOWNLOAD));
  h += F(",ask:");    h += jsStr(T(STR_W_INV_DELETE_ASK));
  h += F(",loc:");    h += jsStr(T(STR_W_INV_LOCATION));
  h += F(",rem:");    h += jsStr(T(STR_W_INV_REMAINING));
  h += F(",lot:");    h += jsStr(T(STR_W_INV_LOT));
  h += F(",err:");    h += jsStr(T(STR_W_LOAD_FAIL));
  h += F(",sbuf:");   h += jsStr(T(STR_W_INV_STANDBUF));
  h += F(",errs:");   h += jsStr(T(STR_W_INV_ERRORS));
  h += F(",impAsk:"); h += jsStr(T(STR_W_INV_IMPORT_ASK));
  h += F(",impBad:"); h += jsStr(T(STR_W_INV_IMPORT_BAD));
  h += F(",impOk:");  h += jsStr(T(STR_W_INV_IMPORT_OK));
  h += F(",slot:");   h += jsStr(T(STR_W_INV_SLOT));
  h += F(",stand:");  h += jsStr(T(STR_W_INV_STAND));
  h += F(",copied:"); h += jsStr(T(STR_W_INV_COPIED));
  h += F(",hist:");   h += jsStr(T(STR_W_INV_HISTORY));
  h += F(",weigh:");  h += jsStr(T(STR_W_INV_WEIGH));
  h += F(",change:"); h += jsStr(T(STR_W_INV_CHANGE));
  h += F(",wipe:");   h += jsStr(T(STR_W_INV_WIPE));
  h += F(",wipeAsk:"); h += jsStr(T(STR_W_INV_WIPE_ASK));
  h += F(",standAge:"); h += jsStr(T(STR_W_INV_STAND_AGE));
  h += F("};"
         "let IV=[],IF='active',IQ='',IS='id_desc',IMAP={};"
         "let IST={active:0,seq:0,last_backup:0,now:0,catalog_age:-1,card:false};"
         "function ive(s){const d=document.createElement('div');d.textContent=String(s==null?'':s);"
         "return d.innerHTML.replace(/\\\"/g,'&quot;');}"
         "function ivName(s){const f=s.filament||{},v=f.vendor||{};"
         "return [v.name,f.material,f.name].filter(Boolean).join(' ');}"
         "function ivFiltered(){"
         "const q=IQ.toLowerCase();"
         "let a=IV.filter(s=>IF==='all'||(IF==='archived'?s.archived:!s.archived));"
         "if(q)a=a.filter(s=>(('#'+s.id+' '+ivName(s)+' '+(s.location||'')).toLowerCase().indexOf(q)>=0));"
         "if(IS==='id_asc')a.sort((x,y)=>x.id-y.id);"
         "else if(IS==='name')a.sort((x,y)=>ivName(x).localeCompare(ivName(y)));"
         "else if(IS==='weight')a.sort((x,y)=>(x.remaining_weight||0)-(y.remaining_weight||0));"
         "else a.sort((x,y)=>y.id-x.id);"
         "return a;}"
         "function ivRow(s){"
         "const cur=(s.id===IST.current);"
         "const f=s.filament||{};"
         "let h='<div class=\"listrow\"'+(cur?' style=\"outline:2px solid var(--acc)\"':'')+'><span class=\"nm\">';"
         "h+='#'+s.id+' '+ive(ivName(s))+'</span><span class=\"sz\">';"
         "h+=ive((s.remaining_weight==null?'-':Math.round(s.remaining_weight))+' g');"
         "if(s.location)h+=' &middot; '+ive(s.location);"
         "h+='</span></div><div class=\"inrow\" style=\"margin:4px 0 12px\">';"
         "h+='<button class=\"quiet\" data-a=e data-i='+s.id+'>'+ive(IM.edit)+'</button>';"
         "h+='<button class=\"quiet\" data-a=a data-i='+s.id+'>'+ive(s.archived?IM.unarch:IM.arch)+'</button>';"
         "if(s.archived)h+='<button class=\"danger\" data-a=d data-i='+s.id+' data-ic=rm>'+ive(IM.del)+'</button>';"
         "h+='</div>';return h;}"
         "function ivDraw(){"
         "const a=ivFiltered();"
         "let h='';"
         "for(const s of a)h+='<div data-row='+s.id+'>'+ivRow(s)+'</div>';"
         "$('iv-l').innerHTML=h||('<p class=\"hint\">-</p>');"
         "$('iv-n').textContent=IM.near.replace('%d',IST.active);"
         "$('iv-n').className=(IST.active>=320)?'note':'hint';"
         "bindRows();}"
         "function ivPatch(id,b){"
         "post('/api/inventory/spool?id='+id,JSON.stringify(b)).then(r=>{"
         "if(r.ok){ivLoad();return;}"
         "flash('iv-m',(r.json&&r.json.code==='LS-19')?IM.conf:IM.err,true,5000);"
         "if(r.json&&r.json.code==='LS-19')ivLoad();});}"
         "function ivDelete(id){post('/api/inventory/spool/delete?id='+id,'').then(r=>{"
         "if(r.ok)ivLoad();else flash('iv-m',IM.err,true,5000);});}"
         "function ivEdit(s){"
         "const r=$('iv-l').querySelector('[data-row=\"'+s.id+'\"]');if(!r)return;"
         "let h='<div class=\"inrow\" style=\"margin:4px 0 12px\">';"
         "h+='<input type=\"number\" id=\"e-r-'+s.id+'\" value=\"'+(s.remaining_weight==null?'':Math.round(s.remaining_weight))+'\" placeholder=\"'+ive(IM.rem)+'\">';"
         "h+='<input type=\"text\" id=\"e-l-'+s.id+'\" value=\"'+ive(s.location||'')+'\" placeholder=\"'+ive(IM.loc)+'\">';"
         "h+='<input type=\"text\" id=\"e-t-'+s.id+'\" value=\"'+ive(s.lot_nr||'')+'\" placeholder=\"'+ive(IM.lot)+'\">';"
         "h+='<button class=\"quiet\" data-a=sv data-i='+s.id+'>'+ive(IM.save)+'</button></div>';"
         "r.innerHTML=ivRow(s)+h;"
         "r.querySelector('[data-a=sv]').addEventListener('click',function(){"
         "const body={rev_seq:s.rev_seq};"
         "const rv=$('e-r-'+s.id).value;"
         "if(rv!==''&&Math.round(+rv)!==Math.round(s.remaining_weight||0))body.remaining_weight=Math.round(+rv);"
         "const lv=$('e-l-'+s.id).value;if(lv!==(s.location||''))body.location=lv||null;"
         "const tv=$('e-t-'+s.id).value;if(tv!==(s.lot_nr||''))body.lot_nr=tv||null;"
         "if(Object.keys(body).length>1)ivPatch(s.id,body);else ivDraw();});}"
         "function bindRows(){"
         "$('iv-l').querySelectorAll('[data-a]').forEach(b=>{"
         "b.addEventListener('click',function(){"
         "const id=+b.dataset.i,s=IMAP[id];if(!s)return;"
         "if(b.dataset.a==='a')ivPatch(id,{rev_seq:s.rev_seq,archived:!s.archived});"
         "else if(b.dataset.a==='d'){ask(IM.ask.replace('%d',id),IM.del,true,'rm')"
         ".then(ok=>{if(ok)ivDelete(id);});}"
         "else if(b.dataset.a==='e')ivEdit(s);});});}"
         "function ivStamp(t){return t?new Date(t*1000).toLocaleDateString():IM.never;}"
         "function ivStatus(){"
         "getJson('/api/inventory/status').then(d=>{"
         "if(!d)return;IST=d;"
         "const ts=IST.last_backup;"
         "$('iv-b').textContent=IM.last.replace('%s',ivStamp(ts));"
         "const age=(ts&&IST.now)?Math.floor((IST.now-ts)/86400):-1;"
         "$('iv-o').textContent=(age>=30)?IM.old:'';"
         "$('iv-d').textContent=IM.dl;"
         "$('iv-base').value=IST.base||'';"
         "let st='seq '+IST.seq+' | '+IM.sbuf.replace('%u',IST.sa||0).replace('%u',IST.sb||0).replace('%u',IST.buf||0);"
         "if(IST.catalog_age>=0)st+=' | catalog '+IST.catalog_age+' d';"
         "if(!IST.card)st+=' | no SD';"
         "if(IST.exslot)st+=' | export #'+IST.exslot+(IST.extime?' '+new Date(IST.extime*1000).toLocaleDateString():'');"
         "if(IST.standts){const sd=(IST.now&&IST.now>=IST.standts)?Math.floor((IST.now-IST.standts)/86400):-1;"
         "st+=' | '+(sd>=0?IM.standAge.replace('%d',sd):IM.stand.replace('%s',new Date(IST.standts*1000).toLocaleString()));}"
         "if(IST.archive)st+=' | arch '+IST.archive;"
         "if(IST.errs&&IST.errs.length){st+=' | '+IM.errs+': '+IST.errs.map(e=>e.c+(e.t?' '+new Date(e.t*1000).toLocaleTimeString():'')).join(', ');}"
         "$('iv-st').textContent=st;"
         "if(IV.length)ivDraw();});}"
         "function ivHist(){"
         "getJson('/api/inventory/history?since=0&limit=50').then(d=>{"
         "if(!d||!d.events)return;"
         "const h=document.getElementById('iv-h');if(!h)return;"
         "if(!d.events.length){h.innerHTML='<p class=\"hint\">-</p>';return;}"
         "h.innerHTML=d.events.slice().reverse().map(e=>{"
         "const t=e.time?new Date(e.time*1000).toLocaleString():'';"
         "const k=e.kind==='weigh'?IM.weigh:IM.change;"
         "return '<div class=\"listrow\"><span class=\"nm\">'+ive(t+' '+k+' '+e.key)+'</span>'"
         "+'<span class=\"sz\">'+ive(Math.round(e.before)+' -> '+Math.round(e.after)+' g')+'</span></div>';"
         "}).join('');});}"
         "function ivLoad(){"
         "fetch('/api/inventory/list').then(r=>{if(!r.ok)throw new Error();return r.json();})"
         ".catch(()=>null).then(d=>{"
         "if(!d){$('iv-l').innerHTML='<p class=\"note\">'+ive(IM.err)+'</p>';return;}"
         "IV=d.spools||[];IMAP={};IV.forEach(s=>{IMAP[s.id]=s;});"
         "ivStatus();ivDraw();});}"
         "if($('iv-q')){"
         "$('iv-q').addEventListener('input',function(){IQ=this.value;ivDraw();});"
         "$('iv-f').addEventListener('change',function(){IF=this.value;ivDraw();});"
         "$('iv-s').addEventListener('change',function(){IS=this.value;ivDraw();});"
         "$('iv-r').addEventListener('click',ivLoad);"
         "$('iv-bs').addEventListener('click',function(){"
         "postFlash('/api/inventory/base',$('iv-base').value,'iv-bm',3000);});"
         "if($('iv-imp')){"
         "$('iv-imp').addEventListener('click',function(){$('iv-imp-f').click();});"
         "$('iv-imp-f').addEventListener('change',function(){"
         "const f=this.files&&this.files[0];if(!f)return;"
         "f.text().then(t=>{let d=null;try{d=JSON.parse(t);}catch(e){}"
         "if(!d||d.format_version!==1||!Array.isArray(d.vendors)||!Array.isArray(d.filaments)||!Array.isArray(d.spools))"
         "{flash('iv-im',IM.impBad,true,6000);return;}"
         "const msg=IM.impAsk.replace('%d',d.vendors.length).replace('%d',d.filaments.length).replace('%d',d.spools.length);"
         "ask(msg,WS.yes).then(ok=>{if(!ok)return;"
         "const fd=new FormData();fd.append('file',new Blob([t],{type:'application/json'}),'backup.json');"
         "return fetch('/api/inventory/import',{method:'POST',body:fd})"
         ".then(r=>r.json()).catch(()=>null).then(j=>{"
         "if(j&&j.ok){flash('iv-im',IM.impOk,false,6000);setTimeout(()=>location.reload(),1500);}"
         "else flash('iv-im',(j&&j.msg)?j.msg:IM.impBad,true,8000);});});})"
         ".catch(()=>flash('iv-im',IM.impBad,true,6000));});}"
         "function ivFlat(obj,prefix,o){"
         "for(const k in obj){"
         "if(k==='extra'&&obj[k]&&typeof obj[k]==='object'){"
         "for(const ek in obj[k])o[prefix+'extra.'+ek]=obj[k][ek];continue;}"
         "if(k==='tags'&&Array.isArray(obj[k])){"
         "o[prefix+'tags']=obj[k].map(t=>String(t.uid||'').replace(/[^0-9A-Fa-f]/g,'').toUpperCase()).join(',');continue;}"
         "const v=obj[k];"
         "if(v&&typeof v==='object'&&!Array.isArray(v)){ivFlat(v,prefix+k+'.',o);continue;}"
         "o[prefix+k]=v;}}"
         "function ivSpooly(){"
         "const rows=IV.map(s=>{const o={};ivFlat(s,'',o);"
         "if(o['used_weight']==null&&typeof o['initial_weight']==='number'&&typeof o['remaining_weight']==='number')"
         "o['used_weight']=o['initial_weight']-o['remaining_weight'];"
         "return o;});"
         "const b=new Blob([JSON.stringify(rows)],{type:'application/json'});"
         "const a=document.createElement('a');a.href=URL.createObjectURL(b);"
         "a.download='spooly-export.json';document.body.appendChild(a);a.click();"
         "a.remove();setTimeout(()=>URL.revokeObjectURL(a.href),2000);}"
         "if($('iv-sp'))$('iv-sp').addEventListener('click',ivSpooly);"
         "function ivImpText(t){"
         "let d=null;try{d=JSON.parse(t);}catch(e){}"
         "if(!d||d.format_version!==1||!Array.isArray(d.vendors)||!Array.isArray(d.filaments)||!Array.isArray(d.spools))"
         "{flash('iv-im',IM.impBad,true,6000);return;}"
         "const msg=IM.impAsk.replace('%d',d.vendors.length).replace('%d',d.filaments.length).replace('%d',d.spools.length);"
         "ask(msg,WS.yes).then(ok=>{if(!ok)return;"
         "const fd=new FormData();fd.append('file',new Blob([t],{type:'application/json'}),'backup.json');"
         "return fetch('/api/inventory/import',{method:'POST',body:fd})"
         ".then(r=>r.json()).catch(()=>null).then(j=>{"
         "if(j&&j.ok){flash('iv-im',IM.impOk,false,6000);setTimeout(()=>location.reload(),1500);}"
         "else flash('iv-im',(j&&j.msg)?j.msg:IM.impBad,true,8000);});});}"
         "function ivSlots(){if(!$('iv-slots'))return;"
         "getJson('/api/inventory/slots').then(d=>{"
         "if(!d||!d.slots)return;"
         "for(const s of d.slots){if(!s.present)continue;"
         "const b=document.createElement('button');b.className='quiet';b.textContent=IM.slot.replace('%d',s.n);"
         "b.addEventListener('click',function(){"
         "flash('iv-im',WS.ok,false);"
         "fetch('/api/inventory/slot?n='+s.n).then(r=>{if(!r.ok)throw new Error();return r.text();})"
         ".then(ivImpText).catch(()=>flash('iv-im',IM.impBad,true,6000));});"
         "$('iv-slots').insertBefore(b,$('iv-slots').lastChild);}});}"
         "if($('iv-wipe'))$('iv-wipe').addEventListener('click',function(){"
         "ask(IM.wipeAsk.replace('%d',IST.active),IM.wipe,true,'rm').then(ok=>{"
         "if(!ok)return;post('/api/inventory/wipe','wipe').then(r=>{"
         "if(r.ok){flash('iv-im',WS.ok,false);setTimeout(()=>location.href='/backend',1500);}"
         "else flash('iv-im',WS.err,true,5000);});});});"
         "if($('iv-rep'))$('iv-rep').addEventListener('click',function(){"
         "const rep='SpoolmanScale local inventory report\\n'+JSON.stringify(IST);"
         "if(navigator.clipboard)navigator.clipboard.writeText(rep).then(()=>flash('iv-im',IM.copied,false,4000));});"
         "const qp=new URLSearchParams(location.search).get('spool');"
         "if(qp){IQ='#'+qp;IF='all';$('iv-q').value=IQ;$('iv-f').value='all';}"
         "ivLoad();ivHist();ivSlots();"
         "setInterval(()=>{if(!document.hidden){ivLoad();ivHist();}},5000);}");
  h += F("</script>");
  return h;
}

// Picks the next change after cursor: a record with rev_seq > cursor or a
// deletion mark with seq > cursor. Returns 0 when there is none.
struct LsChange {
  uint32_t seq;
  uint8_t type;
  bool del;
  uint32_t id;
  char key[LS_KEY_CHARS + 1];
};

static bool nextChange(const LsStore* st, uint32_t cursor, LsChange* out) {
  bool found = false;
  uint32_t best = 0;
  uint8_t bestType = 0;
  int bestSlot = -1;
  for (uint32_t i = 0; i < LS_MAX_ACTIVE_SPOOLS; i++) {
    const uint32_t rev = lsRecordRevSeq(&st->spools[i][0]);
    if (rev > cursor && (!found || rev < best)) { best = rev; found = true; bestType = LS_TYPE_SPOOL; bestSlot = (int)i; }
  }
  for (uint32_t i = 0; i < LS_MAX_FILAMENTS; i++) {
    const uint32_t rev = lsRecordRevSeq(&st->filaments[i][0]);
    if (rev > cursor && (!found || rev < best)) { best = rev; found = true; bestType = LS_TYPE_FILAMENT; bestSlot = (int)i; }
  }
  for (uint32_t i = 0; i < LS_MAX_VENDORS; i++) {
    const uint32_t rev = lsRecordRevSeq(&st->vendors[i][0]);
    if (rev > cursor && (!found || rev < best)) { best = rev; found = true; bestType = LS_TYPE_VENDOR; bestSlot = (int)i; }
  }
  bool bestDel = false;
  for (uint16_t j = 0; j < st->marks_count; j++) {
    const LsDeleteMark& m = st->marks[(st->marks_head + j) % LS_DELETE_MARKS];
    if (m.seq > cursor && (!found || m.seq < best)) {
      best = m.seq; found = true; bestType = m.type; bestDel = true; bestSlot = -1;
    }
  }
  if (!found) return false;
  out->seq = best;
  out->type = bestType;
  out->del = bestDel;
  out->id = 0;
  out->key[0] = '\0';
  if (bestDel) {
    for (uint16_t j = 0; j < st->marks_count; j++) {
      const LsDeleteMark& m = st->marks[(st->marks_head + j) % LS_DELETE_MARKS];
      if (m.seq == best && m.type == bestType) {
        memcpy(out->key, m.ss_key, LS_KEY_CHARS);
        out->key[LS_KEY_CHARS] = '\0';
        break;
      }
    }
  } else if (bestType == LS_TYPE_SPOOL) {
    LsSpoolRec r; (void)lsStoreGetSpool(st, bestSlot, r);
    out->id = r.id; snprintf(out->key, sizeof(out->key), "%s", r.ss_key);
  } else if (bestType == LS_TYPE_FILAMENT) {
    LsFilamentRec r; (void)lsStoreGetFilament(st, bestSlot, r);
    out->id = r.id; snprintf(out->key, sizeof(out->key), "%s", r.ss_key);
  } else {
    LsVendorRec r; (void)lsStoreGetVendor(st, bestSlot, r);
    out->id = r.id; snprintf(out->key, sizeof(out->key), "%s", r.ss_key);
  }
  return true;
}

static const char* typeName(uint8_t t) {
  return t == LS_TYPE_SPOOL ? "spool" : t == LS_TYPE_FILAMENT ? "filament" : "vendor";
}

static void emitChangeData(Jw* w, const LsStore* st, const LsChange& c) {
  if (c.del) { jwRaw(w, "null"); return; }
  if (c.type == LS_TYPE_SPOOL) {
    const int sl = lsStoreFindSpoolById(st, c.id);
    LsSpoolRec s = {}; LsFilamentRec f = {}; LsVendorRec v = {};
    if (sl >= 0) (void)lsStoreGetSpool(st, sl, s);
    const int fs = s.filament_id ? lsStoreFindFilamentById(st, s.filament_id) : -1;
    if (fs >= 0) (void)lsStoreGetFilament(st, fs, f);
    if (f.id) {
      const int vs = lsStoreFindVendorById(st, f.vendor_id);
      if (vs >= 0) (void)lsStoreGetVendor(st, vs, v);
    }
    jwSpool(w, s, f.id ? &f : nullptr, v.id ? &v : nullptr, nullptr);
  } else if (c.type == LS_TYPE_FILAMENT) {
    const int sl = lsStoreFindFilamentById(st, c.id);
    LsFilamentRec f = {}; LsVendorRec v = {};
    if (sl >= 0) (void)lsStoreGetFilament(st, sl, f);
    const int vs = f.vendor_id ? lsStoreFindVendorById(st, f.vendor_id) : -1;
    if (vs >= 0) (void)lsStoreGetVendor(st, vs, v);
    jwFilament(w, f, v.id ? &v : nullptr);
  } else if (c.type == LS_TYPE_VENDOR) {
    const int sl = lsStoreFindVendorById(st, c.id);
    LsVendorRec v = {};
    if (sl >= 0) (void)lsStoreGetVendor(st, sl, v);
    jwVendor(w, v);
  } else {
    jwRaw(w, "null");
  }
}

static void routes(WebServer& srv) {
  srv.on("/api/inventory/list", HTTP_GET, [&srv]() {
    if (!backendProfileIsLocal()) { srv.send(404, "text/plain", T(STR_W_ERROR)); return; }
    if (!webRequire(srv, GATE_OPEN, T(STR_W_NAV_INVENTORY))) return;
    localInventoryLock();
    const LsStore* st = localInventoryStore();
    if (!st) { localInventoryUnlock(); srv.send(503, "application/json", "{\"error\":\"not ready\"}"); return; }
    srv.setContentLength(CONTENT_LENGTH_UNKNOWN);
    srv.send(200, "application/json", "");
    streamSpools(srv, st);
    localInventoryUnlock();
  });

  srv.on("/api/inventory/export", HTTP_GET, [&srv]() {
    if (!backendProfileIsLocal()) { srv.send(404, "text/plain", T(STR_W_ERROR)); return; }
    if (!webRequire(srv, GATE_OPEN, T(STR_W_NAV_INVENTORY))) return;
    localInventoryLock();
    const LsStore* st = localInventoryStore();
    if (!st) { localInventoryUnlock(); srv.send(503, "application/json", "{\"error\":\"not ready\"}"); return; }
    char* buf = pageBuf();
    const time_t now = time(nullptr);
    const uint32_t stamp = now > 1000000000 ? (uint32_t)now : 0;
    srv.setContentLength(CONTENT_LENGTH_UNKNOWN);
    srv.send(200, "application/json", "");
    LsExportOut eo = { stamp, buf, INV_PAGE_BUF, webExportSink, &srv, localExportHistory, nullptr, lsArchiveExportJson, localInventoryDev() };
    const bool ok = buf && lsExportWrite(st, eo);
    if (!ok) srv.sendContent("{}");
    srv.sendContent("");
    localInventoryUnlock();
    if (stamp) prefsPutUInt("ls_backup", stamp);
    logSD("Web: inventory backup downloaded");
  });

  srv.on("/api/inventory/spool", HTTP_POST, [&srv]() {
    if (!backendProfileIsLocal()) { srv.send(404, "text/plain", T(STR_W_ERROR)); return; }
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_INVENTORY))) return;
    const long id = srv.arg("id").toInt();
    char* out = respBuf();
    if (id <= 0 || !out) { srv.send(400, "text/plain", T(STR_W_ERROR)); return; }
    char path[40];
    snprintf(path, sizeof(path), "/api/v1/spool/%ld", id);
    const String b = srv.arg("plain");
    LsSpoolmanReq req = { "PATCH", path, nullptr, (const uint8_t*)b.c_str(), b.length() };
    int status = 500;
    if (!localStorageHandle(req, out, 8192, &status)) status = 503;
    if (status >= 200 && status < 300) web_spool_refresh_id = (int)id;
    srv.send(status, "application/json", out);
  });

  srv.on("/api/inventory/spool/delete", HTTP_POST, [&srv]() {
    if (!backendProfileIsLocal()) { srv.send(404, "text/plain", T(STR_W_ERROR)); return; }
    if (!webRequire(srv, GATE_MAINT, T(STR_W_NAV_INVENTORY))) return;
    const long id = srv.arg("id").toInt();
    char* out = respBuf();
    if (id <= 0 || !out) { srv.send(400, "text/plain", T(STR_W_ERROR)); return; }
    char path[40];
    snprintf(path, sizeof(path), "/api/v1/spool/%ld", id);
    LsSpoolmanReq req = { "DELETE", path, nullptr, nullptr, 0 };
    int status = 500;
    if (!localStorageHandle(req, out, 8192, &status)) status = 503;
    srv.send(status, "application/json", out);
  });

  srv.on("/api/inventory/changes", HTTP_GET, [&srv]() {
    if (!backendProfileIsLocal()) { srv.send(404, "text/plain", T(STR_W_ERROR)); return; }
    if (!webRequire(srv, GATE_OPEN, T(STR_W_NAV_INVENTORY))) return;
    const uint32_t since = srv.hasArg("since")
        ? (uint32_t)strtoul(srv.arg("since").c_str(), nullptr, 10) : 0;
    long limit = srv.hasArg("limit") ? srv.arg("limit").toInt() : 50;
    if (limit < 1) limit = 1;
    if (limit > 50) limit = 50;
    localInventoryLock();
    const LsStore* st = localInventoryStore();
    if (!st) { localInventoryUnlock(); srv.send(503, "application/json", "{\"error\":\"not ready\"}"); return; }
    const uint32_t seq = st->seq;
    const bool resync = since > seq || lsStoreFullResyncRequired(st, since);
    char id[LS_INV_ID_CHARS + 1];
    snprintf(id, sizeof(id), "%s", st->inventory_id);
    char* buf = pageBuf();
    srv.setContentLength(CONTENT_LENGTH_UNKNOWN);
    srv.send(200, "application/json", "");
    srv.sendContent("{\"format_version\":1,\"inventory_id\":\"");
    srv.sendContent(id);
    char small[128];
    snprintf(small, sizeof(small), "\",\"from_seq\":%u,", (unsigned)since);
    srv.sendContent(small);
    if (resync) {
      snprintf(small, sizeof(small),
               "\"to_seq\":%u,\"more\":false,\"full_resync_required\":true,\"changes\":[]}",
               (unsigned)seq);
      srv.sendContent(small);
      srv.sendContent("");
    } else {
      srv.sendContent("\"full_resync_required\":false,\"changes\":[");
    }
    if (!resync) {
      uint32_t cursor = since;
      bool first = true;
      long emitted = 0;
      bool more = false;
      size_t bytes = 0;
      while (buf && emitted < limit && bytes < 24576) {
        LsChange c;
        if (!nextChange(st, cursor, &c)) break;
        Jw w; jwInit(&w, buf, INV_PAGE_BUF);
        jwCh(&w, '{');
        jwStr(&w, "seq"); jwCh(&w, ':'); jwU(&w, c.seq); jwCh(&w, ',');
        jwStr(&w, "type"); jwCh(&w, ':'); jwStr(&w, typeName(c.type)); jwCh(&w, ',');
        jwStr(&w, "op"); jwCh(&w, ':'); jwStr(&w, c.del ? "delete" : "upsert"); jwCh(&w, ',');
        jwStr(&w, "key"); jwCh(&w, ':'); jwStr(&w, c.key); jwCh(&w, ',');
        jwStr(&w, "updated_at"); jwCh(&w, ':'); jwU(&w, c.seq); jwCh(&w, ',');
        jwStr(&w, "data"); jwCh(&w, ':');
        emitChangeData(&w, st, c);
        jwCh(&w, '}');
        if (!w.ok) break;
        if (!first) srv.sendContent(",");
        first = false;
        srv.sendContent(buf, w.pos);
        bytes += w.pos;
        cursor = c.seq;
        emitted++;
      }
      if (emitted == limit) {
        LsChange peek;
        more = nextChange(st, cursor, &peek);
      }
      if (!more && cursor < seq) cursor = seq;
      snprintf(small, sizeof(small), "],\"more\":%s,\"to_seq\":%u}", more ? "true" : "false",
               (unsigned)cursor);
      srv.sendContent(small);
      srv.sendContent("");
    }
    localInventoryUnlock();
  });

  srv.on("/api/inventory/changes/ack", HTTP_POST, [&srv]() {
    if (!backendProfileIsLocal()) { srv.send(404, "text/plain", T(STR_W_ERROR)); return; }
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_INVENTORY))) return;
    uint32_t seq = srv.hasArg("seq") ? (uint32_t)strtoul(srv.arg("seq").c_str(), nullptr, 10) : 0;
    if (seq == 0) seq = (uint32_t)strtoul(srv.arg("plain").c_str(), nullptr, 10);
    const bool ok = localInventorySetAck(seq, "web");
    srv.send(ok ? 200 : 500, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
  });

  srv.on("/api/inventory/base", HTTP_POST, [&srv]() {
    if (!backendProfileIsLocal()) { srv.send(404, "text/plain", T(STR_W_ERROR)); return; }
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_INVENTORY))) return;
    String b = srv.arg("plain");
    b.trim();
    if (b.length() == 0) {
      prefsRemoveKey("ls_base");
      srv.send(200, "text/plain", T(STR_W_SAVED));
      return;
    }
    if (!b.startsWith("http://") && !b.startsWith("https://")) b = "http://" + b;
    while (b.length() > 8 && b.endsWith("/")) b.remove(b.length() - 1);
    bool ok = b.length() <= 79;
    for (size_t i = 0; ok && i < b.length(); i++) if (!spoolLinkCharOk(b[i])) ok = false;
    if (!ok) { srv.send(400, "text/plain", T(STR_W_ERROR)); return; }
    prefsPutString("ls_base", b.c_str());
    srv.send(200, "text/plain", T(STR_W_SAVED));
  });

  srv.on(UriBraces("/s/{}"), HTTP_GET, [&srv]() {
    if (!webRequire(srv, GATE_OPEN, T(STR_W_NAV_INVENTORY))) return;
    const String key = srv.pathArg(0);
    uint32_t id = 0;
    if (backendProfileIsLocal()) {
      localInventoryLock();
      const LsStore* st = localInventoryStore();
      if (st) {
        for (uint32_t i = 0; i < LS_MAX_ACTIVE_SPOOLS; i++) {
          LsSpoolRec sp;
          if (lsStoreGetSpool(st, (int)i, sp) != LS_OK) continue;
          if (strncmp(sp.ss_key, key.c_str(), LS_KEY_CHARS) == 0) { id = sp.id; break; }
        }
      }
      localInventoryUnlock();
    } else if (backendMode() == BACKEND_SPOOLMAN) {
      (void)spoolmanCreateSpoolField(backendBaseUrl(), "ss_key", 4000);
      JsonDocument doc;
      const int code = spoolmanFindSpoolByExtraField(backendBaseUrl(), "ss_key", key.c_str(), doc, 8000);
      if (code == 200) {
        for (JsonObjectConst sp : doc.as<JsonArrayConst>()) {
          const char* v = sp["extra"]["ss_key"] | "";
          char norm[LS_KEY_CHARS + 1] = "";
          if (v[0] == '"') { snprintf(norm, sizeof(norm), "%.*s", (int)LS_KEY_CHARS, v + 1); }
          else snprintf(norm, sizeof(norm), "%.*s", (int)LS_KEY_CHARS, v);
          if (strncmp(norm, key.c_str(), LS_KEY_CHARS) == 0) { id = sp["id"] | 0; break; }
        }
      }
    }
    if (!id) { srv.send(404, "text/plain", "Not found"); return; }
    if (backendProfileIsLocal()) {
      char loc[48];
      snprintf(loc, sizeof(loc), "/inventory?spool=%u", (unsigned)id);
      srv.sendHeader("Location", loc);
      srv.send(302, "text/plain", "");
      return;
    }
    String html = webShellHead(T(STR_W_NAV_INVENTORY));
    html += webShellHeader();
    html += F("<div class='grid'><div class='card wide'><h2>Spool #");
    html += String((unsigned)id);
    html += F("</h2><p class='hint'><a class='go' href='/backend'>");
    html += T(STR_W_NAV_BACKEND);
    html += F(" &#8599;</a></p></div></div>");
    html += webShellFoot();
    srv.sendHeader("X-Frame-Options", "DENY");
    srv.send(200, "text/html", html);
  });

  srv.on("/api/inventory/import", HTTP_POST, [&srv]() {
    if (!backendProfileIsLocal()) { srv.send(404, "text/plain", T(STR_W_ERROR)); return; }
    if (!webRequire(srv, GATE_MAINT, T(STR_W_NAV_INVENTORY))) return;
    if (s_imp_refused || s_imp_failed || !s_imp_ok) {
      char out[200];
      const char* msg = s_imp_err[0] ? s_imp_err : "import";
      snprintf(out, sizeof(out), "{\"ok\":false,\"code\":\"LS-13\",\"msg\":\"%s\"}", msg);
      srv.send(422, "application/json", out);
    } else {
      srv.send(200, "application/json", "{\"ok\":true}");
    }
    s_imp_ok = false;
    s_imp_refused = false;
    s_imp_failed = false;
    s_imp_err[0] = '\0';
  }, [&srv]() {
    HTTPUpload& up = srv.upload();
    if (up.status == UPLOAD_FILE_START) {
      closeInventoryImport(true);
      s_imp_ok = false; s_imp_failed = false; s_imp_err[0] = '\0';
      s_imp_len = 0;
      s_imp_refused = !webAllowed(srv, GATE_MAINT);
      if (s_imp_refused) return;
      s_imp_file = SD.open(LS_IMPORT_TMP_PATH, FILE_WRITE);
      s_imp_file_ok = (bool)s_imp_file;
      if (!s_imp_file_ok) {
        s_imp_failed = true;
        snprintf(s_imp_err, sizeof(s_imp_err), "open");
      }
      return;
    }
    if (s_imp_refused) return;
    if (s_imp_failed || !s_imp_file_ok) {
      if (up.status == UPLOAD_FILE_END || up.status == UPLOAD_FILE_ABORTED)
        closeInventoryImport(true);
      return;
    }
    if (up.status == UPLOAD_FILE_WRITE) {
      if (s_imp_len + up.currentSize > INV_IMPORT_MAX) {
        s_imp_failed = true;
        snprintf(s_imp_err, sizeof(s_imp_err), "file too large");
        closeInventoryImport(true);
        return;
      }
      if (s_imp_file.write(up.buf, up.currentSize) != up.currentSize) {
        s_imp_failed = true;
        snprintf(s_imp_err, sizeof(s_imp_err), "write");
        closeInventoryImport(true);
        return;
      }
      s_imp_len += up.currentSize;
    } else if (up.status == UPLOAD_FILE_END) {
      if (s_imp_file_ok) { s_imp_file.close(); s_imp_file_ok = false; }
      if (!s_imp_failed) {
        const LsStatus st = localInventoryImportFile(LS_IMPORT_TMP_PATH, s_imp_err,
                                                     sizeof(s_imp_err));
        s_imp_ok = (st == LS_OK);
        if (!s_imp_ok && !s_imp_err[0]) snprintf(s_imp_err, sizeof(s_imp_err), "import");
      }
      SD.remove(LS_IMPORT_TMP_PATH);
    } else if (up.status == UPLOAD_FILE_ABORTED) {
      s_imp_failed = true;
      snprintf(s_imp_err, sizeof(s_imp_err), "aborted");
      closeInventoryImport(true);
    }
  });

  srv.on("/api/inventory/history", HTTP_GET, [&srv]() {
    if (!backendProfileIsLocal()) { srv.send(404, "text/plain", T(STR_W_ERROR)); return; }
    if (!webRequire(srv, GATE_OPEN, T(STR_W_NAV_INVENTORY))) return;
    const uint32_t since = srv.hasArg("since")
        ? (uint32_t)strtoul(srv.arg("since").c_str(), nullptr, 10) : 0;
    long limit = srv.hasArg("limit") ? srv.arg("limit").toInt() : 50;
    if (limit < 1) limit = 1;
    if (limit > 200) limit = 200;
    localInventoryLock();
    const LsStore* st = localInventoryStore();
    char inv[LS_INV_ID_CHARS + 1] = "";
    uint32_t seq = 0;
    if (st) { snprintf(inv, sizeof(inv), "%s", st->inventory_id); seq = st->seq; }
    localInventoryUnlock();
    const uint32_t used = localInventoryHistoryUsed();
    const uint32_t total = used / LS_HISTORY_EVENT_BYTES;
    srv.setContentLength(CONTENT_LENGTH_UNKNOWN);
    srv.send(200, "application/json", "");
    char head[160];
    snprintf(head, sizeof(head),
             "{\"format_version\":1,\"inventory_id\":\"%s\",\"since\":%u,\"events\":[",
             inv, (unsigned)since);
    srv.sendContent(head);
    bool first = true, more = false;
    long emitted = 0;
    size_t bytes = 0;
    uint32_t last_seq = since;
    char item[320];
    for (uint32_t i = 0; i < total; i++) {
      LsHistoryEvent e;
      if (!localInventoryHistoryRead(i, &e)) continue;
      if (e.seq <= since) continue;
      if (emitted >= limit || bytes >= 24576) { more = true; break; }
      const int n = snprintf(item, sizeof(item),
          "%s{\"seq\":%u,\"time\":%u,\"key\":\"%s\",\"source\":%u,"
          "\"kind\":\"%s\",\"field_id\":%u,\"before\":%.2f,\"after\":%.2f}",
          first ? "" : ",", (unsigned)e.seq, (unsigned)e.time, e.ss_key,
          (unsigned)e.source, e.kind == LS_HIST_WEIGH ? "weigh" : "change",
          (unsigned)e.field_id, (double)e.before, (double)e.after);
      if (n <= 0 || (size_t)n >= sizeof(item)) continue;
      srv.sendContent(item, (size_t)n);
      bytes += (size_t)n;
      first = false;
      emitted++;
      last_seq = e.seq;
    }
    char tail[96];
    if (!more && last_seq < seq) last_seq = seq;
    snprintf(tail, sizeof(tail), "],\"more\":%s,\"to_seq\":%u}",
             more ? "true" : "false", (unsigned)last_seq);
    srv.sendContent(tail);
    srv.sendContent("");
  });

  srv.on("/api/inventory/slots", HTTP_GET, [&srv]() {
    if (!backendProfileIsLocal()) { srv.send(404, "text/plain", T(STR_W_ERROR)); return; }
    if (!webRequire(srv, GATE_MAINT, T(STR_W_NAV_INVENTORY))) return;
    String out = F("{\"slots\":[");
    for (uint32_t s = 1; s <= LS_EXPORT_SLOTS; s++) {
      char path[64];
      lsPathExportSlot(s, path, sizeof(path));
      bool present = false;
      File f = SD.open(path, "r");
      if (f) { present = (uint32_t)f.size() == (uint32_t)LS_EXPORT_SLOT_BYTES; f.close(); }
      if (s > 1) out += ',';
      out += F("{\"n\":"); out += String((unsigned)s);
      out += F(",\"present\":"); out += present ? F("true") : F("false"); out += '}';
    }
    out += F("]}");
    srv.send(200, "application/json", out);
  });

  srv.on("/api/inventory/slot", HTTP_GET, [&srv]() {
    if (!backendProfileIsLocal()) { srv.send(404, "text/plain", T(STR_W_ERROR)); return; }
    if (!webRequire(srv, GATE_MAINT, T(STR_W_NAV_INVENTORY))) return;
    const long n = srv.arg("n").toInt();
    if (n < 1 || n > (long)LS_EXPORT_SLOTS) { srv.send(400, "text/plain", T(STR_W_ERROR)); return; }
    char path[64];
    lsPathExportSlot((uint32_t)n, path, sizeof(path));
    File f = SD.open(path, "r");
    if (!f) { srv.send(404, "text/plain", "Not found"); return; }
    srv.setContentLength(CONTENT_LENGTH_UNKNOWN);
    srv.send(200, "application/json", "");
    char chunk[2048];
    while (f.available()) {
      const int r = f.read((uint8_t*)chunk, sizeof(chunk));
      if (r <= 0) break;
      srv.sendContent(chunk, (size_t)r);
    }
    f.close();
    srv.sendContent("");
  });

  srv.on("/api/inventory/wipe", HTTP_POST, [&srv]() {
    if (!backendProfileIsLocal()) { srv.send(404, "text/plain", T(STR_W_ERROR)); return; }
    if (!webRequire(srv, GATE_MAINT, T(STR_W_NAV_INVENTORY))) return;
    if (srv.arg("plain") != "wipe") { srv.send(400, "text/plain", T(STR_W_ERROR)); return; }
    const bool ok = localInventoryWipeCard();
    srv.send(ok ? 200 : 500, "text/plain", ok ? T(STR_W_SAVED) : T(STR_W_ERROR));
    delay(400);
    ESP.restart();
  });

  srv.on("/api/inventory/status", HTTP_GET, [&srv]() {
    if (!backendProfileIsLocal()) { srv.send(404, "text/plain", T(STR_W_ERROR)); return; }
    if (!webRequire(srv, GATE_OPEN, T(STR_W_NAV_INVENTORY))) return;
    const LocalStatusInfo si = localInventoryStatus();
    const LocalCatalogInfo ci = localCatalogInfo();
    const int32_t active = localStorageActiveSpoolCount();
    const time_t now = time(nullptr);
    const uint32_t backup = prefsGetUInt("ls_backup", 0);
    int cat_age = -1;
    if (ci.present && ci.build_time && now > 1000000000 && (uint32_t)now >= ci.build_time)
      cat_age = (int)(((uint32_t)now - ci.build_time) / 86400u);
    char base[96];
    (void)localInventoryBaseUrl(base, sizeof(base));
    String out = F("{\"ready\":");
    out += si.ready ? F("true") : F("false");
    out += F(",\"active\":"); out += String((int)active);
    out += F(",\"seq\":"); out += String((unsigned)si.seq);
    out += F(",\"last_backup\":"); out += String((unsigned)backup);
    out += F(",\"now\":"); out += String((unsigned)(now > 1000000000 ? now : 0));
    out += F(",\"catalog_age\":"); out += String(cat_age);
    out += F(",\"catalog_entries\":"); out += String((unsigned)ci.entries);
    out += F(",\"card\":"); out += si.card ? F("true") : F("false");
    out += F(",\"dirty\":"); out += si.dirty ? F("true") : F("false");
    out += F(",\"current\":"); out += String((unsigned)(sm_id > 0 ? sm_id : 0));
    out += F(",\"base\":\""); out += jsonEsc(base);
    out += F("\",\"sa\":"); out += String((unsigned)(si.slot_valid[0] ? si.slot_seq[0] : 0));
    out += F(",\"sb\":"); out += String((unsigned)(si.slot_valid[1] ? si.slot_seq[1] : 0));
    out += F(",\"exslot\":"); out += String((unsigned)prefsGetUChar("ls_export_slot", 0));
    out += F(",\"extime\":"); out += String((unsigned)prefsGetUInt("ls_export_time", 0));
    out += F(",\"standts\":"); out += String((unsigned)prefsGetUInt("ls_stand_ts", 0));
    out += F(",\"archive\":"); out += String((unsigned)si.archive_count);
    out += F(",\"buf\":"); out += String((unsigned)si.buffer_pct);
    out += F(",\"errs\":[");
    for (uint8_t k = 0; k < si.error_count; k++) {
      if (k) out += ',';
      out += F("{\"c\":\""); out += si.errors[k]; out += F("\",\"t\":"); out += String((unsigned)si.error_times[k]); out += '}';
    }
    out += F("]}");
    srv.send(200, "application/json", out);
  });
}

extern const WebPage PAGE_INVENTORY;
const WebPage PAGE_INVENTORY = {
  "/inventory", label, GATE_OPEN, applies, body, routes
};
