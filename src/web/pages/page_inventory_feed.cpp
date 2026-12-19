#include "web/pages/page_inventory_feed.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <WebServer.h>
#include <esp_heap_caps.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hardware/local_storage_hw.h"
#include "services/backend_profiles.h"
#include "services/local_archive.h"
#include "services/local_storage.h"
#include "web/web_access.h"

// Last on purpose: T() is a macro, see page_backend.cpp.
#include "lang.h"

static char* feedRespBuf() {
  static char* buf = nullptr;
  if (!buf) buf = (char*)heap_caps_malloc(8192, MALLOC_CAP_SPIRAM);
  return buf;
}

// Serialized write bodies live in PSRAM: the loop task stack is only 8 KB
// and the route handlers below use a few KB of record structs on it.
static char* feedPayloadBuf() {
  static char* buf = nullptr;
  if (!buf) buf = (char*)heap_caps_malloc(8192, MALLOC_CAP_SPIRAM);
  return buf;
}

static int feedCall(const char* method, const char* path, const char* body,
                    char* out, size_t out_size) {
  if (!out || out_size == 0) return 500;
  LsSpoolmanReq req = { method, path, nullptr, (const uint8_t*)body,
                        body ? strlen(body) : 0 };
  int status = 500;
  if (!localStorageHandle(req, out, out_size, &status)) status = 503;
  return status;
}

static bool feedFindSpool(const JsonObjectConst& data, uint32_t* id, uint32_t* rev,
                          bool* archived, char* keyOut) {
  const uint32_t wantId = (uint32_t)(data["id"] | 0);
  const char* wantKey = data["extra"]["ss_key"] | data["ss_key"] | "";
  if (keyOut) keyOut[0] = '\0';
  if (wantKey && strlen(wantKey) == LS_KEY_CHARS && keyOut) memcpy(keyOut, wantKey, LS_KEY_CHARS);
  *id = 0; *rev = 0; *archived = false;
  LsStorage* dev = localInventoryDev();
  if (!dev || !dev->store || !dev->archive) return false;
  localInventoryLock();
  for (uint32_t i = 0; i < LS_MAX_ACTIVE_SPOOLS; i++) {
    if (lsRecordEmpty(dev->store->spools[i])) continue;
    char k[LS_KEY_CHARS + 1u];
    lsRecordKey(dev->store->spools[i], k);
    const uint32_t rid = lsRecordId(dev->store->spools[i]);
    const bool match = wantId ? rid == wantId : (wantKey[0] && strlen(wantKey) == LS_KEY_CHARS &&
                                                 strncmp(k, wantKey, LS_KEY_CHARS) == 0);
    if (!match) continue;
    *id = rid;
    *rev = lsRecordRevSeq(dev->store->spools[i]);
    if (keyOut) snprintf(keyOut, LS_KEY_CHARS + 1u, "%s", k);
    *archived = false;
    localInventoryUnlock();
    return true;
  }
  const int ai = wantId ? lsArchiveFindByNumber(dev->archive, wantId)
                        : (wantKey[0] ? lsArchiveFindByTag(dev->store, dev->archive, wantKey) : -1);
  if (ai >= 0) {
    const LsArchiveIndexEntry& e = dev->archive->entries[ai];
    *id = e.spool_id;
    *rev = e.rev_seq;
    if (keyOut) lsArchiveIndexEntryKey(&e, keyOut);
    *archived = true;
    localInventoryUnlock();
    return true;
  }
  localInventoryUnlock();
  return false;
}

static bool feedEnsureVendor(const JsonObjectConst& vj, uint32_t* vendorId, char* out, size_t n) {
  *vendorId = 0;
  if (vj.isNull()) return true;
  const uint32_t vid = (uint32_t)(vj["id"] | 0);
  const char* vname = vj["name"] | "";
  if (vid) {
    char path[48];
    snprintf(path, sizeof(path), "/api/v1/vendor/%u", (unsigned)vid);
    if (feedCall("GET", path, nullptr, out, n) == 200) { *vendorId = vid; return true; }
  }
  if (vid == 0 && !vname[0]) return true;
  JsonDocument body;
  JsonObject o = body.to<JsonObject>();
  if (vname[0]) o["name"] = vname;
  for (const char* k : { "empty_spool_weight", "external_id", "comment", "extra" })
    if (!vj[k].isNull()) o[k] = vj[k];
  char* payload = feedPayloadBuf();
  if (!payload || measureJson(body) + 1 > 8192) return false;
  serializeJson(body, payload, 8192);
  const char* method = "POST";
  char path[48] = "/api/v1/vendor";
  if (vid) {
    method = "PATCH";
    snprintf(path, sizeof(path), "/api/v1/vendor/%u", (unsigned)vid);
  } else {
    // match an existing maker by name before creating another
    LsStorage* dev = localInventoryDev();
    if (dev && dev->store) {
      localInventoryLock();
      for (uint32_t i = 0; i < LS_MAX_VENDORS; i++) {
        LsVendorRec v;
        if (lsStoreGetVendor(dev->store, (int)i, v) == LS_OK &&
            strcasecmp(v.name, vname) == 0) { *vendorId = v.id; break; }
      }
      localInventoryUnlock();
      if (*vendorId) return true;
    }
  }
  const int st = feedCall(method, path, payload, out, n);
  if (st != 200 && st != 201) return false;
  JsonDocument resp;
  if (deserializeJson(resp, out)) return false;
  *vendorId = (uint32_t)(resp["id"] | 0);
  return *vendorId != 0;
}

static bool feedEnsureFilament(const JsonObjectConst& fj, uint32_t* filId, char* out, size_t n) {
  *filId = (uint32_t)(fj["id"] | 0);
  if (fj.isNull() || (!fj["id"].is<uint32_t>() && !fj["name"].is<const char*>()))
    return *filId != 0;
  const char* sskey = fj["extra"]["ss_key"] | "";
  LsStorage* dev = localInventoryDev();
  uint32_t existingId = 0;
  if (dev && dev->store) {
    localInventoryLock();
    for (uint32_t i = 0; i < LS_MAX_FILAMENTS; i++) {
      if (lsRecordEmpty(dev->store->filaments[i])) continue;
      const uint32_t rid = lsRecordId(dev->store->filaments[i]);
      char k[LS_KEY_CHARS + 1u];
      lsRecordKey(dev->store->filaments[i], k);
      if ((*filId && rid == *filId) || (sskey[0] && strlen(sskey) == LS_KEY_CHARS &&
                                       strncmp(k, sskey, LS_KEY_CHARS) == 0)) {
        existingId = rid; break;
      }
    }
    localInventoryUnlock();
  }
  uint32_t vendorId = 0;
  JsonObjectConst vj = fj["vendor"].as<JsonObjectConst>();
  if (!feedEnsureVendor(vj, &vendorId, out, n)) return false;
  if (!existingId && *filId) {
    char path[48];
    snprintf(path, sizeof(path), "/api/v1/filament/%u", (unsigned)*filId);
    if (feedCall("GET", path, nullptr, out, n) == 200) existingId = *filId;
  }
  JsonDocument body;
  JsonObject o = body.to<JsonObject>();
  for (const char* k : { "name", "material", "density", "diameter", "weight", "spool_weight",
                         "price", "article_number", "external_id", "color_hex",
                         "multi_color_hexes", "multi_color_direction", "settings_extruder_temp",
                         "settings_bed_temp", "comment", "extra" })
    if (!fj[k].isNull()) o[k] = fj[k];
  if (vendorId) o["vendor_id"] = vendorId;
  else if (fj["vendor_id"].is<uint32_t>()) o["vendor_id"] = fj["vendor_id"];
  char* payload = feedPayloadBuf();
  if (!payload || measureJson(body) + 1 > 8192) return false;
  serializeJson(body, payload, 8192);
  const char* method = existingId ? "PATCH" : "POST";
  char path[48];
  if (existingId) snprintf(path, sizeof(path), "/api/v1/filament/%u", (unsigned)existingId);
  else snprintf(path, sizeof(path), "/api/v1/filament");
  const int st = feedCall(method, path, payload, out, n);
  if (st != 200 && st != 201) return false;
  JsonDocument resp;
  if (deserializeJson(resp, out)) return false;
  *filId = (uint32_t)(resp["id"] | 0);
  return *filId != 0;
}

static void feedCopySpoolFields(const JsonObjectConst& data, JsonObject body) {
  for (const char* k : { "initial_weight", "used_weight", "spool_weight", "price", "location",
                         "lot_nr", "comment", "extra", "registered", "first_used", "last_used" })
    if (!data[k].isNull()) body[k] = data[k];
}

static bool feedSyncTags(uint32_t spoolId, const JsonObjectConst& data, JsonObject result,
                         char* out, size_t n) {
  JsonArrayConst tags = data["tags"].as<JsonArrayConst>();
  if (tags.isNull()) return true;
  JsonDocument cur;
  char path[64];
  snprintf(path, sizeof(path), "/api/v1/spool/%u", (unsigned)spoolId);
  if (feedCall("GET", path, nullptr, out, n) != 200 || deserializeJson(cur, out)) return false;
  JsonArray curTags = cur["tags"].as<JsonArray>();
  // unlink tags that are no longer wanted
  for (JsonObjectConst ct : curTags) {
    const char* cuid = ct["uid"] | "";
    bool wanted = false;
    for (JsonObjectConst wt : tags) {
      const char* uid = wt["uid"] | "";
      if (!strcmp(cuid, uid)) { wanted = true; break; }
    }
    if (!wanted && cuid[0]) {
      char dp[160];
      snprintf(dp, sizeof(dp), "/api/v1/spool/%u/tag/%s", (unsigned)spoolId, cuid);
      (void)feedCall("DELETE", dp, nullptr, out, n);
    }
  }
  for (JsonObjectConst wt : tags) {
    const char* uid = wt["uid"] | "";
    if (!uid[0]) continue;
    JsonDocument body;
    body["uid"] = uid;
    if (wt["format"].is<const char*>()) body["format"] = wt["format"];
    char payload[160];
    serializeJson(body, payload, sizeof(payload));
    snprintf(path, sizeof(path), "/api/v1/spool/%u/tag", (unsigned)spoolId);
    const int st = feedCall("POST", path, payload, out, n);
    if (st == 409) {
      if (!result["warnings"].is<JsonArray>()) result["warnings"].to<JsonArray>();
      result["warnings"].to<JsonArray>().add(uid);
    }
  }
  return true;
}

static int feedUpsertSpool(const JsonDocument& doc, JsonObjectConst item, JsonObject result,
                           char* out, size_t n) {
  JsonObjectConst data = item["data"].is<JsonObjectConst>() ? item["data"].as<JsonObjectConst>()
                                                            : item;
  uint32_t id = 0, curRev = 0;
  bool archived = false;
  char key[LS_KEY_CHARS + 1u] = "";
  const bool exists = feedFindSpool(data, &id, &curRev, &archived, key);
  int hasBase = -1;
  uint32_t base = 0;
  if (item["base_rev_seq"].is<int>()) { hasBase = 1; base = (uint32_t)(item["base_rev_seq"] | 0); }
  else if (item["base_rev"].is<int>()) { hasBase = 1; base = (uint32_t)(item["base_rev"] | 0); }
  else if (item["rev_seq"].is<int>()) { hasBase = 1; base = (uint32_t)(item["rev_seq"] | 0); }
  else if (data["rev_seq"].is<int>()) { hasBase = 1; base = (uint32_t)(data["rev_seq"] | 0); }
  if (hasBase == 1 && base != curRev) {
    result["status"] = 409;
    result["code"] = "LS-19";
    result["spool_id"] = id ? id : (uint32_t)(data["id"] | 0);
    result["id"] = result["spool_id"];
    result["current_rev_seq"] = curRev;
    result["ok"] = false;
    return 409;
  }
  const bool wantArchived = data["archived"].is<bool>() ? data["archived"].as<bool>() : archived;
  if (exists && archived && wantArchived) {
    result["id"] = id;
    result["rev_seq"] = curRev;
    result["status"] = 200;
    result["ok"] = true;
    return 200;
  }
  if (exists && archived && !wantArchived) {
    char pbody[64];
    snprintf(pbody, sizeof(pbody), "{\"archived\":false}");
    char path[48];
    snprintf(path, sizeof(path), "/api/v1/spool/%u", (unsigned)id);
    const int st = feedCall("PATCH", path, pbody, out, n);
    if (st != 200) { result["status"] = st; result["ok"] = false; return st; }
  }
  uint32_t filamentId = 0;
  JsonObjectConst fil = data["filament"].as<JsonObjectConst>();
  if (exists) {
    // keep the existing filament when the delta only changes spool fields
    LsSpoolRec sp;
    LsStorage* dev = localInventoryDev();
    if (dev && dev->store && lsStoreFindSpoolRec(dev->store, id, sp) == LS_OK)
      filamentId = sp.filament_id;
  }
  if (!exists || fil["id"].is<uint32_t>() || fil["name"].is<const char*>()) {
    if (!feedEnsureFilament(fil, &filamentId, out, n)) {
      result["status"] = 422; result["code"] = "filament"; result["ok"] = false;
      return 422;
    }
  }
  if (!filamentId) {
    result["status"] = 422; result["code"] = "filament_id"; result["ok"] = false;
    return 422;
  }
  JsonDocument body;
  JsonObject o = body.to<JsonObject>();
  feedCopySpoolFields(data, o);
  o["filament_id"] = filamentId;
  if (exists && !archived) o["rev_seq"] = curRev;
  char* payload = feedPayloadBuf();
  if (!payload || measureJson(body) + 1 > 8192) {
    result["status"] = 413; result["code"] = "payload"; result["ok"] = false;
    return 413;
  }
  serializeJson(body, payload, 8192);
  char path[48];
  if (exists && !archived) snprintf(path, sizeof(path), "/api/v1/spool/%u", (unsigned)id);
  else snprintf(path, sizeof(path), "/api/v1/spool");
  const char* method = (exists && !archived) ? "PATCH" : "POST";
  int st = feedCall(method, path, payload, out, n);
  if (st == 409) {
    JsonDocument errDoc;
    uint32_t newRev = curRev;
    if (!deserializeJson(errDoc, out)) newRev = (uint32_t)(errDoc["current_rev_seq"] | curRev);
    result["status"] = 409; result["code"] = "LS-19"; result["ok"] = false;
    result["spool_id"] = id ? id : (uint32_t)(data["id"] | 0);
    result["current_rev_seq"] = newRev;
    return 409;
  }
  if (st != 200 && st != 201) {
    result["status"] = st; result["ok"] = false;
    if (id) result["spool_id"] = id;
    return st;
  }
  JsonDocument resp;
  if (!deserializeJson(resp, out)) {
    id = (uint32_t)(resp["id"] | id);
    result["id"] = id;
  }
  if (wantArchived && !archived && id) {
    char pbody[32] = "{\"archived\":true}";
    snprintf(path, sizeof(path), "/api/v1/spool/%u", (unsigned)id);
    st = feedCall("PATCH", path, pbody, out, n);
    if (st != 200) { result["status"] = st; result["ok"] = false; return st; }
  }
  if (!wantArchived && id) (void)feedSyncTags(id, data, result, out, n);
  uint32_t nid = 0, nrev = 0; bool narch = false;
  if (feedFindSpool(data, &nid, &nrev, &narch, key) || (id && !nid)) {
    if (!nid) nid = id;
    result["id"] = nid;
    result["rev_seq"] = nrev;
  }
  result["status"] = 200;
  result["ok"] = true;
  return 200;
}

static int feedEntry(const JsonDocument& doc, JsonObjectConst item, JsonObject result,
                     char* out, size_t n) {
  (void)doc;
  const char* op = item["op"] | "upsert";
  JsonObjectConst data = item["data"].is<JsonObjectConst>() ? item["data"].as<JsonObjectConst>()
                                                            : item;
  const char* type = item["type"] | "spool";
  if (!strcmp(op, "delete")) {
    if (!strcmp(type, "spool")) {
      uint32_t id = (uint32_t)(item["spool_id"] | data["id"] | 0);
      uint32_t rev = 0; bool arch = false; char key[LS_KEY_CHARS + 1u] = "";
      if (!id) {
        JsonDocument tmp;
        tmp["id"] = 0;
        tmp["extra"]["ss_key"] = item["key"] | data["extra"]["ss_key"] | "";
        (void)feedFindSpool(tmp.as<JsonObjectConst>(), &id, &rev, &arch, key);
      } else {
        (void)feedFindSpool(data, &id, &rev, &arch, key);
      }
      if (!id) { result["status"] = 404; result["ok"] = false; return 404; }
      if (arch) {
        result["status"] = 200; result["ok"] = true; result["id"] = id;
        result["spool_id"] = id; result["rev_seq"] = rev;
        return 200;
      }
      char pbody[32] = "{\"archived\":true}";
      char path[48];
      snprintf(path, sizeof(path), "/api/v1/spool/%u", (unsigned)id);
      const int st = feedCall("PATCH", path, pbody, out, n);
      result["status"] = st; result["ok"] = st == 200; result["id"] = id; result["spool_id"] = id;
      return st;
    }
    char path[64];
    const uint32_t id = (uint32_t)(item["id"] | data["id"] | 0);
    snprintf(path, sizeof(path), "/api/v1/%s/%u", type, (unsigned)id);
    const int st = feedCall("DELETE", path, nullptr, out, n);
    result["status"] = st; result["ok"] = st >= 200 && st < 300; result["id"] = id;
    return st;
  }
  if (!strcmp(type, "spool")) return feedUpsertSpool(doc, item, result, out, n);
  if (!strcmp(type, "filament")) {
    uint32_t fid = 0;
    char* tmp = feedRespBuf();
    if (!feedEnsureFilament(data, &fid, tmp, 8192)) {
      result["status"] = 422; result["ok"] = false; return 422;
    }
    result["id"] = fid; result["status"] = 200; result["ok"] = true;
    return 200;
  }
  if (!strcmp(type, "vendor")) {
    uint32_t vid = 0;
    char* tmp = feedRespBuf();
    if (!feedEnsureVendor(data, &vid, tmp, 8192)) {
      result["status"] = 422; result["ok"] = false; return 422;
    }
    result["id"] = vid; result["status"] = 200; result["ok"] = true;
    return 200;
  }
  result["status"] = 400; result["ok"] = false;
  return 400;
}

static void feedCapacityRoute(WebServer& srv) {
  srv.on("/api/inventory/capacity", HTTP_GET, [&srv]() {
    if (!backendProfileIsLocal()) { srv.send(404, "text/plain", T(STR_W_ERROR)); return; }
    if (!webRequire(srv, GATE_OPEN, T(STR_W_NAV_INVENTORY))) return;
    uint32_t spools = 0, vendors = 0, filaments = 0, archive = 0;
    localInventoryLock();
    LsStorage* dev = localInventoryDev();
    if (dev && dev->store) {
      for (uint32_t i = 0; i < LS_MAX_ACTIVE_SPOOLS; i++) {
        if (lsRecordEmpty(dev->store->spools[i])) continue;
        spools++;
      }
      for (uint32_t i = 0; i < LS_MAX_VENDORS; i++)
        if (!lsRecordEmpty(dev->store->vendors[i])) vendors++;
      for (uint32_t i = 0; i < LS_MAX_FILAMENTS; i++)
        if (!lsRecordEmpty(dev->store->filaments[i])) filaments++;
      if (dev->archive) archive = dev->archive->count;
    }
    localInventoryUnlock();
    const uint32_t sf = spools < LS_MAX_ACTIVE_SPOOLS ? LS_MAX_ACTIVE_SPOOLS - spools : 0;
    const uint32_t vf = vendors < LS_MAX_VENDORS ? LS_MAX_VENDORS - vendors : 0;
    const uint32_t ff = filaments < LS_MAX_FILAMENTS ? LS_MAX_FILAMENTS - filaments : 0;
    const uint32_t af = archive < LS_MAX_ARCHIVE_SPOOLS ? LS_MAX_ARCHIVE_SPOOLS - archive : 0;
    char out[512];
    snprintf(out, sizeof(out),
        "{\"spools\":{\"limit\":%u,\"used\":%u,\"free\":%u},"
        "\"active\":{\"limit\":%u,\"used\":%u,\"free\":%u},"
        "\"vendors\":{\"limit\":%u,\"used\":%u,\"free\":%u},"
        "\"filaments\":{\"limit\":%u,\"used\":%u,\"free\":%u},"
        "\"archive\":{\"limit\":%u,\"used\":%u,\"free\":%u},"
        "\"spool_limit\":%u,\"spool_used\":%u,\"spool_free\":%u,"
        "\"vendor_limit\":%u,\"vendor_used\":%u,\"vendor_free\":%u,"
        "\"filament_limit\":%u,\"filament_used\":%u,\"filament_free\":%u,"
        "\"archive_limit\":%u,\"archive_used\":%u,\"archive_free\":%u}",
        LS_MAX_ACTIVE_SPOOLS, spools, sf, LS_MAX_ACTIVE_SPOOLS, spools, sf,
        LS_MAX_VENDORS, vendors, vf, LS_MAX_FILAMENTS, filaments, ff,
        LS_MAX_ARCHIVE_SPOOLS, archive, af,
        LS_MAX_ACTIVE_SPOOLS, spools, sf, LS_MAX_VENDORS, vendors, vf,
        LS_MAX_FILAMENTS, filaments, ff, LS_MAX_ARCHIVE_SPOOLS, archive, af);
    srv.send(200, "application/json", out);
  });
}

static void feedDeltaRoute(WebServer& srv) {
  srv.on("/api/inventory/delta", HTTP_POST, [&srv]() {
    if (!backendProfileIsLocal()) { srv.send(404, "text/plain", T(STR_W_ERROR)); return; }
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_INVENTORY))) return;
    const String body = srv.hasArg("plain") ? srv.arg("plain") : String();
    JsonDocument doc;
    if (deserializeJson(doc, body)) {
      srv.send(400, "application/json", "{\"ok\":false,\"code\":\"json\"}");
      return;
    }
    const JsonArrayConst items = doc["changes"].is<JsonArrayConst>()
        ? doc["changes"].as<JsonArrayConst>() : doc["spools"].as<JsonArrayConst>();
    char* out = feedRespBuf();
    if (!out || items.isNull()) {
      srv.send(400, "application/json", "{\"ok\":false,\"code\":\"changes\"}");
      return;
    }
    srv.setContentLength(CONTENT_LENGTH_UNKNOWN);
    srv.send(200, "application/json", "");
    srv.sendContent("{\"ok\":true,\"results\":[");
    int i = 0;
    bool allOk = true;
    for (JsonObjectConst item : items) {
      JsonDocument rdoc;
      JsonObject res = rdoc.to<JsonObject>();
      const int st = feedEntry(doc, item, res, out, 8192);
      res["index"] = i;
      (void)st;
      if (!res["ok"].is<bool>() || !res["ok"].as<bool>()) allOk = false;
      char rbuf[512];
      serializeJson(res, rbuf, sizeof(rbuf));
      if (i) srv.sendContent(",");
      srv.sendContent(rbuf);
      i++;
    }
    char tail[64];
    snprintf(tail, sizeof(tail), "],\"ok\":%s,\"count\":%d}", allOk ? "true" : "false", i);
    srv.sendContent(tail);
    srv.sendContent("");
  });
}

void invRegisterFeedRoutes(WebServer& srv) {
  feedCapacityRoute(srv);
  feedDeltaRoute(srv);
}
