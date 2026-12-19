#include "services/local_spoolman_body.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "services/local_spoolman_query.h"

// ------------------------------------------------------------
//  Query / body helpers
// ------------------------------------------------------------

// Returns a pointer to a NUL-terminated copy of the value of key in a
// query string ("a=b&c=d"), or null. No percent decoding (UIDs are hex).
static const char* qsGet(const char* query, const char* key) {
  static char val[80];
  if (!query || !key) return nullptr;
  const size_t klen = strlen(key);
  const char* p = query;
  while (*p) {
    if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
      const char* v = p + klen + 1;
      size_t i = 0;
      while (v[i] && v[i] != '&' && i + 1 < sizeof(val)) { val[i] = v[i]; i++; }
      val[i] = '\0';
      return val;
    }
    const char* amp = strchr(p, '&');
    if (!amp) break;
    p = amp + 1;
  }
  return nullptr;
}

// Reads a JSON number at the first top-level key (loose, no nested search).
float lsBodyNum(const uint8_t* body, size_t len, const char* key, bool* present) {
  *present = false;
  char pat[48];
  snprintf(pat, sizeof(pat), "\"%s\"", key);
  const char* s = (const char*)body;
  const char* end = s + len;
  const char* k = strstr(s, pat);
  if (!k) return 0.0f;
  const char* colon = strchr(k + strlen(pat), ':');
  if (!colon || colon >= end) return 0.0f;
  *present = true;
  return (float)atof(colon + 1);
}

// Skips blanks after the colon of the value that follows key.
static const char* bodyValue(const uint8_t* body, size_t len, const char* key, const char** end_out) {
  char pat[48];
  snprintf(pat, sizeof(pat), "\"%s\"", key);
  const char* s = (const char*)body;
  const char* end = s + len;
  const char* k = strstr(s, pat);
  if (!k) return nullptr;
  const char* colon = strchr(k + strlen(pat), ':');
  if (!colon || colon >= end) return nullptr;
  const char* v = colon + 1;
  while (v < end && (*v == ' ' || *v == '\t' || *v == '\r' || *v == '\n')) v++;
  if (end_out) *end_out = end;
  return v < end ? v : nullptr;
}

bool lsBodyStr(const uint8_t* body, size_t len, const char* key, char* out, size_t out_size) {
  out[0] = '\0';
  const char* end = nullptr;
  const char* v = bodyValue(body, len, key, &end);
  // Only a JSON string value counts; null, a number or true/false is not one.
  if (!v || *v != '"') return false;
  const char* q2 = (const char*)memchr(v + 1, '"', (size_t)(end - (v + 1)));
  if (!q2) return false;
  size_t n = (size_t)(q2 - (v + 1));
  if (n >= out_size) n = out_size - 1;
  memcpy(out, v + 1, n);
  out[n] = '\0';
  return true;
}

bool lsBodyBool(const uint8_t* body, size_t len, const char* key, bool* out) {
  const char* end = nullptr;
  const char* v = bodyValue(body, len, key, &end);
  if (!v) return false;
  if ((size_t)(end - v) >= 4 && strncmp(v, "true", 4) == 0) { *out = true; return true; }
  if ((size_t)(end - v) >= 5 && strncmp(v, "false", 5) == 0) { *out = false; return true; }
  return false;
}

// True when the value of key is the JSON literal null (an explicit clear).
bool lsBodyNull(const uint8_t* body, size_t len, const char* key) {
  const char* end = nullptr;
  const char* v = bodyValue(body, len, key, &end);
  return v && (size_t)(end - v) >= 4 && strncmp(v, "null", 4) == 0;
}

bool lsBodyRevSeq(const uint8_t* body, size_t len, uint32_t* out) {
  bool present = false;
  const float v = lsBodyNum(body, len, "rev_seq", &present);
  if (!present) return false;
  *out = (uint32_t)v;
  return true;
}

// Whether the query asks for archived spools.
// Percent-decodes a query value ("%22X%20Y%22" -> "\"X Y\"").
static void urlDecode(const char* in, char* out, size_t n) {
  size_t o = 0;
  for (const char* p = in; *p && o + 1 < n; p++) {
    if (*p == '%' && p[1] && p[2]) {
      const char hi = p[1], lo = p[2];
      const int a = (hi >= '0' && hi <= '9') ? hi - '0' : (hi >= 'A' && hi <= 'F') ? hi - 'A' + 10 : (hi >= 'a' && hi <= 'f') ? hi - 'a' + 10 : -1;
      const int b = (lo >= '0' && lo <= '9') ? lo - '0' : (lo >= 'A' && lo <= 'F') ? lo - 'A' + 10 : (lo >= 'a' && lo <= 'f') ? lo - 'a' + 10 : -1;
      if (a >= 0 && b >= 0) { out[o++] = (char)((a << 4) | b); p += 2; continue; }
    }
    out[o++] = (*p == '+') ? ' ' : *p;
  }
  out[o] = '\0';
}

// An exact-match query value: decoded and with Spoolman's surrounding quotes
// removed ("name=%22Bambu%20Lab%22"). False when the key is not in the query.
bool lsQueryExact(const char* query, const char* key, char* out, size_t n) {
  const char* raw = qsGet(query, key);
  if (!raw) return false;
  char dec[192];
  urlDecode(raw, dec, sizeof(dec));
  size_t len = strlen(dec);
  if (len >= 2 && dec[0] == '"' && dec[len - 1] == '"') {
    memmove(dec, dec + 1, len - 2);
    dec[len - 2] = '\0';
  }
  snprintf(out, n, "%s", dec);
  return true;
}

// A plain (unquoted) query value, percent-decoded. False when the key is absent.
bool lsQPlain(const char* query, const char* key, char* out, size_t n) {
  const char* raw = qsGet(query, key);
  if (!raw) { if (out && n) out[0] = '\0'; return false; }
  char dec[160];
  urlDecode(raw, dec, sizeof(dec));
  snprintf(out, n, "%s", dec);
  return true;
}


bool lsQueryAllowArchived(const char* query) {
  const char* v = qsGet(query, "allow_archived");
  return v && strcmp(v, "true") == 0;
}

// Copies a query value into a local buffer (qsGet() uses one shared buffer,
// so a second call overwrites the first).
bool lsQueryCopy(const char* query, const char* key, char* out, size_t n) {
  const char* v = qsGet(query, key);
  if (!v) return false;
  snprintf(out, n, "%s", v);
  return true;
}

// "YYYY-MM-DDTHH:MM:SSZ" -> epoch seconds (0 for empty or bad).
uint32_t lsParseIsoTime(const char* s) {
  if (!s || !s[0]) return 0;
  int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
  if (sscanf(s, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &se) < 3) return 0;
  if (y < 1970 || mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
  int yy = y - (mo <= 2);
  const int era = (yy >= 0 ? yy : yy - 399) / 400;
  const unsigned yoe = (unsigned)(yy - era * 400);
  const unsigned doy = (153u * (mo + (mo > 2 ? -3 : 9)) + 2u) / 5u + (unsigned)d - 1u;
  const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
  const long days = (long)era * 146097L + (long)doe - 719468L;
  if (days < 0) return 0;
  const long sec = days * 86400L + h * 3600L + mi * 60L + se;
  return sec > 0 ? (uint32_t)sec : 0;
}

// ------------------------------------------------------------
//  Strict JSON body helpers (strings with escapes, nested values)
// ------------------------------------------------------------

static const char* skipWsPtr(const char* p, const char* end) {
  while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
  return p;
}

static const char* skipStrPtr(const char* p, const char* end) {
  if (p >= end || *p != '"') return nullptr;
  p++;
  while (p < end) {
    if (*p == '\\') { p += 2; continue; }
    if (*p == '"') return p + 1;
    p++;
  }
  return nullptr;
}

static const char* skipValPtr(const char* p, const char* end) {
  p = skipWsPtr(p, end);
  if (p >= end) return nullptr;
  if (*p == '"') return skipStrPtr(p, end);
  if (*p == '{' || *p == '[') {
    int depth = 0;
    while (p < end) {
      if (*p == '"') { p = skipStrPtr(p, end); if (!p) return nullptr; continue; }
      if (*p == '{' || *p == '[') depth++;
      else if (*p == '}' || *p == ']') { depth--; if (depth == 0) return p + 1; }
      p++;
    }
    return nullptr;
  }
  while (p < end && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\t' &&
         *p != '\r' && *p != '\n') p++;
  return p;
}

bool lsBodyValueSpan(const uint8_t* body, size_t len, const char* key,
                     const char** start, size_t* out_len) {
  if (!body || !key || !start || !out_len) return false;
  const char* p = skipWsPtr((const char*)body, (const char*)body + len);
  const char* end = (const char*)body + len;
  if (p >= end || *p != '{') return false;
  p++;
  bool expect_key = true;
  while (p < end) {
    p = skipWsPtr(p, end);
    if (p >= end) return false;
    if (*p == '}') return false;
    if (!expect_key) {
      if (*p != ',') return false;
      p = skipWsPtr(p + 1, end);
      expect_key = true;
      continue;
    }
    const char* ke = skipStrPtr(p, end);
    if (!ke) return false;
    const char* colon = skipWsPtr(ke, end);
    if (colon >= end || *colon != ':') return false;
    const char* vs = skipWsPtr(colon + 1, end);
    const char* ve = skipValPtr(vs, end);
    if (!ve) return false;
    size_t klen = 0;
    char kbuf[64];
    if (lsJsonDecodeString(p, (size_t)(ke - p), kbuf, sizeof(kbuf), &klen) &&
        strcmp(kbuf, key) == 0) {
      *start = vs;
      *out_len = (size_t)(ve - vs);
      return true;
    }
    p = ve;
    expect_key = false;
  }
  return false;
}

bool lsJsonDecodeString(const char* start, size_t len, char* out, size_t out_size, size_t* used) {
  if (!start || len < 2 || start[0] != '"' || start[len - 1] != '"' || !out || out_size == 0)
    return false;
  size_t o = 0;
  const char* p = start + 1;
  const char* end = start + len - 1;
  while (p < end) {
    unsigned char c = (unsigned char)*p++;
    if (c == '\\') {
      if (p >= end) return false;
      char e = *p++;
      switch (e) {
        case '"': c = '"'; break;
        case '\\': c = '\\'; break;
        case '/': c = '/'; break;
        case 'b': c = '\b'; break;
        case 'f': c = '\f'; break;
        case 'n': c = '\n'; break;
        case 'r': c = '\r'; break;
        case 't': c = '\t'; break;
        case 'u': {
          if (p + 4 > end) return false;
          uint32_t cp = 0;
          for (int i = 0; i < 4; i++) {
            char h = *p++;
            int v = (h >= '0' && h <= '9') ? h - '0' : (h >= 'a' && h <= 'f') ? h - 'a' + 10 :
                    (h >= 'A' && h <= 'F') ? h - 'A' + 10 : -1;
            if (v < 0) return false;
            cp = (cp << 4) | (uint32_t)v;
          }
          char tmp[4]; size_t k = 0;
          if (cp < 0x80) tmp[k++] = (char)cp;
          else if (cp < 0x800) { tmp[k++] = (char)(0xC0 | (cp >> 6)); tmp[k++] = (char)(0x80 | (cp & 0x3F)); }
          else { tmp[k++] = (char)(0xE0 | (cp >> 12)); tmp[k++] = (char)(0x80 | ((cp >> 6) & 0x3F)); tmp[k++] = (char)(0x80 | (cp & 0x3F)); }
          for (size_t i = 0; i < k && o + 1 < out_size; i++) out[o++] = tmp[i];
          continue;
        }
        default: return false;
      }
    }
    if (o + 1 >= out_size) { out[o] = '\0'; if (used) *used = o; return false; }
    out[o++] = (char)c;
  }
  out[o] = '\0';
  if (used) *used = o;
  return true;
}

bool lsBodyStrDecoded(const uint8_t* body, size_t len, const char* key, char* out, size_t out_size) {
  if (out && out_size) out[0] = '\0';
  const char* s = nullptr; size_t n = 0;
  if (!lsBodyValueSpan(body, len, key, &s, &n) || n == 0 || s[0] != '"') return false;
  return lsJsonDecodeString(s, n, out, out_size, nullptr);
}

// Iterates members of a JSON object. Returns false when done.
bool lsJsonNextObjectMember(LsJsonIter* it, char* key, size_t key_cap,
                            const char** val_start, size_t* val_len) {
  const char* p = skipWsPtr(it->p, it->end);
  if (p >= it->end || *p == '}') { it->p = p; return false; }
  if (!it->first) {
    if (*p != ',') { it->p = p; return false; }
    p = skipWsPtr(p + 1, it->end);
  }
  it->first = false;
  const char* ke = skipStrPtr(p, it->end);
  if (!ke) { it->p = p; return false; }
  if (key && key_cap) lsJsonDecodeString(p, (size_t)(ke - p), key, key_cap, nullptr);
  const char* colon = skipWsPtr(ke, it->end);
  if (colon >= it->end || *colon != ':') { it->p = p; return false; }
  const char* vs = skipWsPtr(colon + 1, it->end);
  const char* ve = skipValPtr(vs, it->end);
  if (!ve) { it->p = p; return false; }
  *val_start = vs;
  *val_len = (size_t)(ve - vs);
  it->p = ve;
  return true;
}

bool lsJsonParseChoices(const char* start, size_t len, char* out, size_t out_size) {
  if (!out || out_size == 0) return false;
  out[0] = '\0';
  if (!start || len == 0) return false;
  if (start[0] == '"') {
    if (!lsJsonDecodeString(start, len, out, out_size, nullptr)) return false;
    return true;
  }
  if (start[0] != '[') return false;
  const char* p = start + 1;
  const char* end = start + len - 1;
  size_t o = 0;
  bool first = true;
  while (p < end) {
    p = skipWsPtr(p, end);
    if (p >= end || *p == ']') break;
    if (!first) {
      if (*p != ',') return false;
      p = skipWsPtr(p + 1, end);
    }
    first = false;
    const char* se = skipStrPtr(p, end);
    if (!se) return false;
    char item[LS_FIELDDEF_CHOICES_MAX];
    if (!lsJsonDecodeString(p, (size_t)(se - p), item, sizeof(item), nullptr)) return false;
    const size_t il = strlen(item);
    if (o && o + 1 < out_size) out[o++] = ',';
    for (size_t i = 0; i < il && o + 1 < out_size; i++) {
      const char c = item[i];
      if (c != ',') out[o++] = c;
    }
    p = se;
  }
  out[o] = '\0';
  return true;
}

bool lsParseBoolToken(const char* s, size_t len, bool* out) {
  if (!s || !out) return false;
  if (len == 4 && strncmp(s, "true", 4) == 0) { *out = true; return true; }
  if (len == 5 && strncmp(s, "false", 5) == 0) { *out = false; return true; }
  if (len == 1 && s[0] == '1') { *out = true; return true; }
  if (len == 1 && s[0] == '0') { *out = false; return true; }
  return false;
}
