#include "web/pages/page_backend_local.h"

#include <stdio.h>

#include "hardware/local_storage_hw.h"
#include "services/backend_profiles.h"
#include "web/web_access.h"
#include "web/web_shell.h"
// Last on purpose: T() is a macro, see page_backend.cpp.
#include "lang.h"

String backendLocalRow() {
  String h;
  h += F("<p class='brow'>");
  h += T(STR_BACKEND_ROW_NOSERVER);
  h += F("</p><div class='btabs'><button class='btab");
  const bool on = backendProfileIsLocal();
  if (on) h += F(" on");
  h += F("' id='bl' type='button'");
  if (on) h += F(" disabled");
  h += F(">");
  h += T(STR_BACKEND_LOCAL);
  h += F("</button></div><span class='msg' id='bl-s'></span>");
  return h;
}

String backendLocalScript() {
  String j;
  char info[360];
  snprintf(info, sizeof(info), "%s %s %s", T(STR_LOCAL_INFO_1), T(STR_LOCAL_INFO_2),
           T(STR_LOCAL_INFO_3));
  j += F("const LM={i:");
  j += jsStr(info);
  j += F(",go:");     j += jsStr(T(STR_SETUP_START));
  j += F(",nocard:"); j += jsStr(T(STR_LOCAL_NO_CARD));
  j += F(",bad:");    j += jsStr(T(STR_LOCAL_CARD_BAD));
  j += F(",found:");  j += jsStr(T(STR_LOCAL_FOUND));
  j += F(",yes:");    j += jsStr(T(STR_AMS_TIMER_YES));
  j += F(",no:");     j += jsStr(T(STR_AMS_TIMER_NO));
  j += F(",failed:"); j += jsStr(T(STR_W_ERROR));
  j += F("};"
         "function lpPoll(n){getJson('/api/local/status').then(d=>{"
         "if(!d){flash('bl-s',LM.failed,true,4000);return;}"
         "if(d.active){location.reload();return;}"
         "if(d.state===2){flash('bl-s',LM.nocard,true,6000);return;}"
         "if(d.state===4){flash('bl-s',LM.bad,true,6000);return;}"
         "if(d.state===3){"
         "ask(LM.found.replace('%d',d.found),LM.yes).then(ok=>{"
         "post('/api/local/adopt',ok?'1':'0').then(r=>{"
         "if(!r.ok){flash('bl-s',LM.failed,true,4000);return;}"
         "if(ok)lpPoll(0);else location.reload();});});return;}"
         "if(n<80)setTimeout(function(){lpPoll(n+1);},500);"
         "else flash('bl-s',LM.failed,true,6000);});}"
         "if($('bl'))$('bl').addEventListener('click',function(){"
         "ask(LM.i,LM.go).then(ok=>{if(!ok)return;"
         "flash('bl-s',WS.ok,false);"
         "post('/api/local/activate','').then(r=>{"
         "if(!r.ok){flash('bl-s',LM.failed,true,4000);return;}"
         "lpPoll(0);});});});");
  return j;
}

void backendLocalRoutes(WebServer &srv) {
  srv.on("/api/local/status", HTTP_GET, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_BACKEND))) return;
    char out[160];
    snprintf(out, sizeof(out),
             "{\"state\":%u,\"found\":%u,\"card\":%s,\"active\":%s}",
             (unsigned)localStorageState(), (unsigned)localStorageFoundCount(),
             localStorageCardReady() ? "true" : "false",
             backendProfileIsLocal() ? "true" : "false");
    srv.send(200, "application/json", out);
  });
  srv.on("/api/local/activate", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_BACKEND))) return;
    localStorageRequestActivate();
    srv.send(202, "application/json", "{\"pending\":true}");
  });
  srv.on("/api/local/adopt", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_BACKEND))) return;
    const bool yes = srv.arg("plain") == "1";
    localStorageAdopt(yes);
    srv.send(202, "application/json", "{\"pending\":true}");
  });
}
