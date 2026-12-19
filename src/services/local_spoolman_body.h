#pragma once

#include <stddef.h>
#include <stdint.h>

float lsBodyNum(const uint8_t* body, size_t len, const char* key, bool* present);
bool  lsBodyStr(const uint8_t* body, size_t len, const char* key, char* out, size_t out_size);
bool  lsBodyBool(const uint8_t* body, size_t len, const char* key, bool* out);
bool  lsBodyNull(const uint8_t* body, size_t len, const char* key);
bool  lsBodyRevSeq(const uint8_t* body, size_t len, uint32_t* out);
bool  lsQPlain(const char* query, const char* key, char* out, size_t n);
bool  lsQueryCopy(const char* query, const char* key, char* out, size_t n);
uint32_t lsParseIsoTime(const char* s);
// Strict helpers over the flat JSON body object.
bool lsBodyValueSpan(const uint8_t* body, size_t len, const char* key,
                     const char** start, size_t* out_len);
bool lsBodyStrDecoded(const uint8_t* body, size_t len, const char* key, char* out, size_t out_size);
bool lsJsonDecodeString(const char* start, size_t len, char* out, size_t out_size, size_t* used);
struct LsJsonIter { const char* p; const char* end; bool first; };
bool lsJsonNextObjectMember(LsJsonIter* it, char* key, size_t key_cap,
                            const char** val_start, size_t* val_len);
bool lsJsonParseChoices(const char* start, size_t len, char* out, size_t out_size);
bool lsParseBoolToken(const char* s, size_t len, bool* out);
