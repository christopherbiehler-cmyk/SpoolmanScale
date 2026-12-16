// Generated from tools/catalog_builder.js by test/test_local_catalog.py.
// Do not edit: change the JS file and copy it here.
#pragma once

static const char CATALOG_BUILDER_JS[] = R"CATJS(
// Builds the compact filament catalog file (format 1) from SpoolmanDB's
// filaments.json. Runs in the browser (global CatalogBuilder) and in Node
// (module.exports) so the host test checks the same code the scale receives.
//
// Format (little endian, 2 MB file, unused tail zero):
//   header 64 B at 0:
//     0..7   "LSCAT01\0"
//     8      version (1)
//     9      header size (64)
//     10..11 reserved
//     12..15 pair count
//     16..19 entry count
//     20..23 entries offset (64 + pair count * 64)
//     24..27 data bytes (entries offset + entries bytes)
//     28..31 payload CRC32 over bytes [64, data bytes)
//     32..35 build time (epoch seconds)
//     36..39 header CRC32 over bytes [0, 36)
//     40..63 reserved
//   pair index at 64, 64 B each:
//     0..31  maker (UTF-8, zero padded, max 31 bytes)
//     32..48 material (max 16 bytes)
//     49..51 reserved
//     52..55 count
//     56..59 entries offset
//     60..63 entries bytes
//   entries: variable records, sorted by maker, material, name:
//     8 length bytes: id, manufacturer, material, name, line, color_hex,
//                     color_hexes (comma list), multi_color_direction
//     the string bytes in that order
//     20 bytes: density f32, diameter f32, weight f32, spool_weight f32,
//               extruder_temp i16, bed_temp i16
(function (root, factory) {
  if (typeof module === 'object' && module.exports) module.exports = factory();
  else root.CatalogBuilder = factory();
}(typeof self !== 'undefined' ? self : this, function () {
  'use strict';
  var FILE_BYTES = 2 * 1024 * 1024;
  var HEADER_BYTES = 64;
  var PAIR_BYTES = 64;
  var MAX_PAIRS = 2400;
  var MAX_ENTRIES = 20000;

  var crcTable = null;
  function crc32(bytes, start, end) {
    if (!crcTable) {
      crcTable = new Uint32Array(256);
      for (var n = 0; n < 256; n++) {
        var c = n;
        for (var k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320 ^ (c >>> 1)) : (c >>> 1);
        crcTable[n] = c >>> 0;
      }
    }
    var c = 0xFFFFFFFF;
    for (var i = start; i < end; i++) c = crcTable[(c ^ bytes[i]) & 0xFF] ^ (c >>> 8);
    return (~c) >>> 0;
  }

  function utf8Cut(text, maxBytes) {
    var s = String(text == null ? '' : text);
    var enc = new TextEncoder().encode(s);
    if (enc.length <= maxBytes) return enc;
    var end = maxBytes;
    while (end > 0 && (enc[end] & 0xC0) === 0x80) end--;
    return enc.slice(0, end);
  }

  function num(v, d) {
    var n = Number(v);
    return isFinite(n) ? n : d;
  }

  function normalise(e) {
    var maker = String(e.manufacturer || '').trim();
    var material = String(e.material || '').trim();
    var name = String(e.name || '').trim();
    var color = e.color_hex ? String(e.color_hex).replace(/^#/, '') : '';
    var hexes = [];
    if (Array.isArray(e.color_hexes)) {
      for (var i = 0; i < e.color_hexes.length && i < 6; i++) {
        var h = String(e.color_hexes[i] || '').replace(/^#/, '');
        if (h) hexes.push(h);
      }
    }
    if (!color && hexes.length) color = hexes[0];
    if (!maker || !material || !name || !color) return null;
    var diam = e.diameter == null ? 1.75 : num(e.diameter, 1.75);
    if (Math.abs(diam - 1.75) > 0.02) return null;
    var id = e.id != null && String(e.id) !== '' ? String(e.id) :
      (maker + '|' + material + '|' + name + '|' + color + '|' + num(e.weight, 0));
    return {
      id: id,
      maker: maker,
      material: material,
      name: name,
      line: String(e.line || ''),
      color: color,
      hexes: hexes.join(','),
      dir: String(e.multi_color_direction || ''),
      density: num(e.density, 0),
      diameter: diam,
      weight: num(e.weight, 0),
      spool_weight: num(e.spool_weight, 0),
      extruder_temp: Math.round(num(e.extruder_temp, 0)),
      bed_temp: Math.round(num(e.bed_temp, 0))
    };
  }

  function lower(a) { return a.toLowerCase(); }

  function encodeEntry(e) {
    var parts = [
      utf8Cut(e.id, 79), utf8Cut(e.maker, 31), utf8Cut(e.material, 16),
      utf8Cut(e.name, 95), utf8Cut(e.line, 24), utf8Cut(e.color, 8),
      utf8Cut(e.hexes, 63), utf8Cut(e.dir, 15)
    ];
    var total = 8 + 20;
    for (var i = 0; i < parts.length; i++) total += parts[i].length;
    var rec = new Uint8Array(total);
    var dv = new DataView(rec.buffer);
    var p = 0;
    for (var j = 0; j < parts.length; j++) { rec[p++] = parts[j].length; }
    for (var k = 0; k < parts.length; k++) { rec.set(parts[k], p); p += parts[k].length; }
    dv.setFloat32(p, e.density, true); p += 4;
    dv.setFloat32(p, e.diameter, true); p += 4;
    dv.setFloat32(p, e.weight, true); p += 4;
    dv.setFloat32(p, e.spool_weight, true); p += 4;
    dv.setInt16(p, e.extruder_temp, true); p += 2;
    dv.setInt16(p, e.bed_temp, true); p += 2;
    return rec;
  }

  function buildCatalog(input, buildTime) {
    var entries = [];
    for (var i = 0; i < input.length; i++) {
      var n = normalise(input[i]);
      if (n) entries.push(n);
    }
    entries.sort(function (a, b) {
      return lower(a.maker).localeCompare(lower(b.maker)) ||
             lower(a.material).localeCompare(lower(b.material)) ||
             lower(a.name).localeCompare(lower(b.name)) ||
             lower(a.id).localeCompare(lower(b.id));
    });
    var pairs = [];
    var cur = null;
    var kept = [];
    for (var j = 0; j < entries.length && kept.length < MAX_ENTRIES; j++) {
      var e = entries[j];
      if (!cur || cur.maker !== e.maker || cur.material !== e.material) {
        if (pairs.length >= MAX_PAIRS) break;
        cur = { maker: e.maker, material: e.material, recs: [], bytes: 0 };
        pairs.push(cur);
      }
      var rec = encodeEntry(e);
      cur.recs.push(rec);
      cur.bytes += rec.length;
      kept.push(e);
    }
    var entriesOffset = HEADER_BYTES + pairs.length * PAIR_BYTES;
    var dataBytes = entriesOffset;
    for (var p = 0; p < pairs.length; p++) dataBytes += pairs[p].bytes;
    if (dataBytes > FILE_BYTES) throw new Error('catalog too large');
    var out = new Uint8Array(FILE_BYTES);
    var dv = new DataView(out.buffer);
    var off = entriesOffset;
    for (var q = 0; q < pairs.length; q++) {
      var pr = pairs[q];
      var po = HEADER_BYTES + q * PAIR_BYTES;
      out.set(utf8Cut(pr.maker, 31), po);
      out.set(utf8Cut(pr.material, 16), po + 32);
      dv.setUint32(po + 52, pr.recs.length, true);
      dv.setUint32(po + 56, off, true);
      dv.setUint32(po + 60, pr.bytes, true);
      for (var r = 0; r < pr.recs.length; r++) {
        out.set(pr.recs[r], off);
        off += pr.recs[r].length;
      }
    }
    out.set(new TextEncoder().encode('LSCAT01\u0000'), 0);
    out[8] = 1;
    out[9] = HEADER_BYTES;
    dv.setUint32(12, pairs.length, true);
    dv.setUint32(16, kept.length, true);
    dv.setUint32(20, entriesOffset, true);
    dv.setUint32(24, dataBytes, true);
    dv.setUint32(28, crc32(out, 64, dataBytes), true);
    dv.setUint32(32, (buildTime == null ? Math.floor(Date.now() / 1000) : buildTime) >>> 0, true);
    dv.setUint32(36, crc32(out, 0, 36), true);
    return { bytes: out, entries: kept.length, pairs: pairs.length, crc: dv.getUint32(28, true) };
  }

  function buildFromFilaments(input, buildTime) {
    if (!Array.isArray(input)) throw new Error('filaments.json is not an array');
    return buildCatalog(input, buildTime);
  }

  return { buildCatalog: buildCatalog, buildFromFilaments: buildFromFilaments, crc32: crc32,
           FILE_BYTES: FILE_BYTES, HEADER_BYTES: HEADER_BYTES, PAIR_BYTES: PAIR_BYTES };
}));
)CATJS";
