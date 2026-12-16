#include "web/pages/page_local_catalog.h"

#include <stdio.h>
#include <time.h>

#include "hardware/local_storage_hw.h"
#include "services/backend_profiles.h"
#include "web/catalog_builder_js.h"
#include "web/web_access.h"
#include "web/web_shell.h"
// Last on purpose: T() is a macro, see page_backend.cpp.
#include "lang.h"

String backendCatalogCard() {
  String h;
  h += F("<div class='card wide'><h2>");
  h += T(STR_LOCAL_CAT_TITLE);
  h += F("</h2><p class='hint' id='lc-i'>");
  h += T(STR_LOCAL_CAT_WAIT);
  h += F("</p><div class='inrow'><button id='lc-b' type='button' data-ic='dl'>");
  h += T(STR_LOCAL_CAT_LOAD);
  h += F("</button><span class='msg' id='lc-s'></span></div></div>");
  return h;
}

String backendCatalogScript() {
  String j;
  j += CATALOG_BUILDER_JS;
  j += F("\nconst CM={none:");
  j += jsStr(T(STR_LOCAL_CAT_NONE));
  j += F(",age:");  j += jsStr(T(STR_LOCAL_CAT_AGE));
  j += F(",old:");  j += jsStr(T(STR_LOCAL_CAT_OLD));
  j += F(",same:"); j += jsStr(T(STR_LOCAL_CAT_SAME));
  j += F(",done:"); j += jsStr(T(STR_LOCAL_CAT_DONE));
  j += F(",wait:"); j += jsStr(T(STR_LOCAL_CAT_WAIT));
  j += F(",err:");  j += jsStr(T(STR_LOCAL_CAT_ERR));
  j += F("};"
         "let CD=null;"
         "function catPaint(d){CD=d;const t=document.getElementById('lc-i');"
         "if(!t)return;"
         "if(!d||!d.present){t.textContent=CM.none;t.className='hint';return;}"
         "t.textContent=CM.age.replace('%d',d.age_days).replace('%d',d.entries);"
         "t.className=d.age_days>=30?'note':'hint';"
         "if(d.age_days>=30)t.textContent+=' '+CM.old;}"
         "function catLoad(){getJson('/api/local/catalog').then(d=>{"
         "if(!d){flash('lc-s',CM.err,true);return;}catPaint(d);});}"
         "function catUpload(list){"
         "const r=CatalogBuilder.buildFromFilaments(list);"
         "if(CD&&CD.present&&CD.crc===r.crc){flash('lc-s',CM.same,false);return null;}"
         "const fd=new FormData();"
         "fd.append('file',new Blob([r.bytes],{type:'application/octet-stream'}),'catalog.bin');"
         "return fetch('/api/local/catalog',{method:'POST',body:fd})"
         ".then(x=>x.json()).catch(()=>null).then(j=>{"
         "if(!j||!j.ok){flash('lc-s',CM.err,true);return;}"
         "flash('lc-s',CM.done.replace('%d',r.entries),false);"
         "setTimeout(()=>location.reload(),800);});}"
         "if(document.getElementById('lc-b')){"
         "catLoad();"
         "$('lc-b').addEventListener('click',function(){"
         "flash('lc-s',CM.wait,false);"
         "fetch('https://donkie.github.io/SpoolmanDB/filaments.json',{cache:'no-cache'})"
         ".then(x=>{if(!x.ok)throw new Error();return x.json();})"
         ".then(catUpload).catch(()=>flash('lc-s',CM.err,true));});}");
  return j;
}

void backendCatalogRoutes(WebServer &srv) {
  srv.on("/api/local/catalog", HTTP_GET, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_BACKEND))) return;
    const LocalCatalogInfo c = localCatalogInfo();
    int age = -1;
    const time_t now = time(nullptr);
    if (c.present && c.build_time > 0 && now > 1000000000 &&
        (uint32_t)now >= c.build_time) {
      age = (int)(((uint32_t)now - c.build_time) / 86400u);
    }
    char out[200];
    snprintf(out, sizeof(out),
             "{\"present\":%s,\"entries\":%u,\"pairs\":%u,\"built\":%u,\"crc\":%u,\"age_days\":%d}",
             c.present ? "true" : "false", (unsigned)c.entries, (unsigned)c.pairs,
             (unsigned)c.build_time, (unsigned)c.payload_crc, age);
    srv.send(200, "application/json", out);
  });

  static bool s_up_ok = false;
  static bool s_up_refused = false;
  srv.on("/api/local/catalog", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_BACKEND))) return;
    const bool ok = s_up_ok && !s_up_refused;
    s_up_ok = false;
    s_up_refused = false;
    srv.send(ok ? 200 : 422, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
  }, [&srv]() {
    HTTPUpload& up = srv.upload();
    if (up.status == UPLOAD_FILE_START) {
      s_up_ok = false;
      s_up_refused = !webAllowed(srv, GATE_CONFIG);
      if (!s_up_refused && !localCatalogUploadBegin(srv.clientContentLength()))
        s_up_refused = true;
      return;
    }
    if (s_up_refused) {
      if (up.status == UPLOAD_FILE_END || up.status == UPLOAD_FILE_ABORTED) s_up_refused = false;
      return;
    }
    if (up.status == UPLOAD_FILE_WRITE) {
      if (!localCatalogUploadChunk(up.buf, up.currentSize)) {
        (void)localCatalogUploadEnd(true);
        s_up_refused = false;
      }
    } else if (up.status == UPLOAD_FILE_ABORTED) {
      (void)localCatalogUploadEnd(true);
    } else if (up.status == UPLOAD_FILE_END) {
      s_up_ok = localCatalogUploadEnd(false);
    }
  });
}
