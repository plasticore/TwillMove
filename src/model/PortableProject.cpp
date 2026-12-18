#include "model/PortableProject.h"

#include "model/ProjectFile.h"
#include "model/Session.h"

#define DR_WAV_NO_STDIO
#include "dr_wav.h"
#define DR_FLAC_NO_STDIO
#define DR_FLAC_NO_OGG
#include "dr_flac.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <set>
#include <string_view>
#include <utility>

namespace twill {
namespace {
using Bytes = std::vector<uint8_t>;
using View = std::string_view;

bool fail(std::string& error, const std::string& reason) {
  error = reason;
  return false;
}

uint32_t be32(const uint8_t* p) {
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}
uint32_t le32(const uint8_t* p) {
  return (uint32_t(p[3]) << 24) | (uint32_t(p[2]) << 16) | (uint32_t(p[1]) << 8) | p[0];
}
uint16_t le16(const uint8_t* p) { return uint16_t(p[0] | (uint16_t(p[1]) << 8)); }
uint16_t be16(const uint8_t* p) { return uint16_t(p[1] | (uint16_t(p[0]) << 8)); }
bool tag(const uint8_t* p, const char* s) { return std::memcmp(p, s, 4) == 0; }

// FIPS 180-4, SHA-256. Processes full blocks in place; never duplicates the audio input.
constexpr uint32_t kSha[64] = {
  0x428a2f98U,0x71374491U,0xb5c0fbcfU,0xe9b5dba5U,0x3956c25bU,0x59f111f1U,0x923f82a4U,0xab1c5ed5U,
  0xd807aa98U,0x12835b01U,0x243185beU,0x550c7dc3U,0x72be5d74U,0x80deb1feU,0x9bdc06a7U,0xc19bf174U,
  0xe49b69c1U,0xefbe4786U,0x0fc19dc6U,0x240ca1ccU,0x2de92c6fU,0x4a7484aaU,0x5cb0a9dcU,0x76f988daU,
  0x983e5152U,0xa831c66dU,0xb00327c8U,0xbf597fc7U,0xc6e00bf3U,0xd5a79147U,0x06ca6351U,0x14292967U,
  0x27b70a85U,0x2e1b2138U,0x4d2c6dfcU,0x53380d13U,0x650a7354U,0x766a0abbU,0x81c2c92eU,0x92722c85U,
  0xa2bfe8a1U,0xa81a664bU,0xc24b8b70U,0xc76c51a3U,0xd192e819U,0xd6990624U,0xf40e3585U,0x106aa070U,
  0x19a4c116U,0x1e376c08U,0x2748774cU,0x34b0bcb5U,0x391c0cb3U,0x4ed8aa4aU,0x5b9cca4fU,0x682e6ff3U,
  0x748f82eeU,0x78a5636fU,0x84c87814U,0x8cc70208U,0x90befffaU,0xa4506cebU,0xbef9a3f7U,0xc67178f2U
};
uint32_t rotr(uint32_t a, unsigned n) { return (a >> n) | (a << (32 - n)); }
void sha_block(std::array<uint32_t,8>& hash, const uint8_t* block) {
  uint32_t w[64];
  for (int i = 0; i < 16; ++i) w[i] = be32(block + 4 * i);
  for (int i = 16; i < 64; ++i) {
    const auto x = w[i-15], y = w[i-2];
    w[i] = w[i-16] + (rotr(x,7) ^ rotr(x,18) ^ (x >> 3)) + w[i-7] + (rotr(y,17) ^ rotr(y,19) ^ (y >> 10));
  }
  auto a=hash[0], b=hash[1], c=hash[2], d=hash[3], e=hash[4], f=hash[5], g=hash[6], h=hash[7];
  for (int i = 0; i < 64; ++i) {
    const auto t1 = h + (rotr(e,6) ^ rotr(e,11) ^ rotr(e,25)) + ((e & f) ^ (~e & g)) + kSha[i] + w[i];
    const auto t2 = (rotr(a,2) ^ rotr(a,13) ^ rotr(a,22)) + ((a & b) ^ (a & c) ^ (b & c));
    h=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
  }
  hash[0]+=a; hash[1]+=b; hash[2]+=c; hash[3]+=d; hash[4]+=e; hash[5]+=f; hash[6]+=g; hash[7]+=h;
}

bool digest(View v) {
  return v.size() == 64 && std::all_of(v.begin(), v.end(), [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
  });
}
bool token(View v) {
  if ((v.size() != 75 && v.size() != 76) || v.substr(0,7) != "assets/" || v[71] != '.' ||
      !digest(v.substr(7,64))) return false;
  auto ext = v.substr(72);
  return ext == "wav" || ext == "aiff" || ext == "flac";
}
bool manifest_fields(const PortableManifest& m, std::string& error) {
  if (!digest(m.song_sha256) || m.song_bytes < 8 || m.song_bytes > kPortableMaxSongBytes)
    return fail(error, "Invalid portable song digest or size");
  if (m.assets.size() > kPortableMaxAssets) return fail(error, "Too many portable assets");
  std::set<View> seen;
  uint64_t total = 0;
  for (const auto& a : m.assets) {
    if (!token(a.token) || !a.bytes || a.bytes > kPortableMaxAssetBytes || a.bytes > kPortableMaxAssetTotal - total)
      return fail(error, "Invalid portable asset name or size limit");
    if (!seen.insert(View(a.token).substr(7,64)).second) return fail(error, "Duplicate portable asset digest");
    total += a.bytes;
  }
  return true;
}
bool decimal(View s, uint64_t limit, uint64_t& value) {
  if (s.empty() || s.size() > 20 || (s.size()>1 && s[0]=='0')) return false;
  uint64_t n = 0;
  for (const char c : s) {
    if (c < '0' || c > '9') return false;
    const auto d = uint64_t(c-'0');
    if (d > limit || n > (limit-d)/10) return false;
    n = n*10 + d;
  }
  value = n;
  return true;
}
bool line(View& rest, View& value) {
  const auto p = rest.find('\n');
  if (p == View::npos || p > 144) return false;
  value = rest.substr(0,p); rest.remove_prefix(p+1);
  return true;
}
bool take_prefix(View& value, View prefix) {
  if (value.size() < prefix.size() || value.substr(0,prefix.size()) != prefix) return false;
  value.remove_prefix(prefix.size());
  return true;
}
bool split(View v, View& left, View& right) {
  const auto p = v.find(' ');
  if (!p || p == View::npos || p+1 >= v.size()) return false;
  left = v.substr(0,p); right = v.substr(p+1);
  return true;
}
std::string track_where(const Project& p, size_t i) {
  std::string s = "Track " + std::to_string(i+1);
  if (!p.tracks[i].name.empty()) {
    auto name = p.tracks[i].name.substr(0,48);
    for (auto& c : name) if (static_cast<unsigned char>(c) < 32 || c == 127) c = '?';
    s += " (" + name + ")";
  }
  return s;
}
bool basic_path(const std::string& p) {
  return p.size() <= 4096 && std::none_of(p.begin(),p.end(),[](unsigned char c){ return c < 32 || c == 127; });
}
std::string ref_where(const Project& p, const PortableReference& r) {
  return track_where(p,r.track) + (r.slot < 0 ? " sample" : " kit slot " + std::to_string(r.slot+1));
}
}  // namespace

std::string portable_sha256(const uint8_t* data, size_t size) {
  if (!data && size) return {};
  std::array<uint32_t,8> h = {0x6a09e667U,0xbb67ae85U,0x3c6ef372U,0xa54ff53aU,
                              0x510e527fU,0x9b05688cU,0x1f83d9abU,0x5be0cd19U};
  size_t left = size;
  while (left >= 64) { sha_block(h,data); data += 64; left -= 64; }
  uint8_t tail[128]{};
  if (left) std::memcpy(tail,data,left);
  tail[left] = 0x80;
  const size_t n = left < 56 ? 64 : 128;
  const uint64_t bits = uint64_t(size)*8;
  for (unsigned i=0; i<8; ++i) tail[n-1-i] = uint8_t(bits >> (8*i));
  sha_block(h,tail);
  if (n == 128) sha_block(h,tail+64);
  constexpr char hex[] = "0123456789abcdef";
  std::string result;
  result.reserve(64);
  for (auto word : h) for (int shift=28; shift>=0; shift-=4) result.push_back(hex[(word >> shift)&15]);
  return result;
}
bool portable_digest(const std::string& hex) { return digest(hex); }
bool portable_token(const std::string& t) { return token(t); }

bool portable_encode_manifest(PortableManifest& m, Bytes& out, std::string& error) {
  if (!manifest_fields(m,error)) return false;
  auto assets = m.assets;
  std::sort(assets.begin(),assets.end(),[](const PortableAsset& a,const PortableAsset& b){return a.token < b.token;});
  std::string body = "TWILLMOVE-MANIFEST 1\nsong " + std::to_string(m.song_bytes) + " " + m.song_sha256 +
                     "\nassets " + std::to_string(assets.size()) + "\n";
  for (const auto& a : assets) body += "asset " + a.token + " " + std::to_string(a.bytes) + "\n";
  auto gen = portable_sha256(reinterpret_cast<const uint8_t*>(body.data()),body.size());
  body += "generation " + gen + "\n";
  if (body.size() > kPortableMaxManifestBytes) return fail(error,"Portable manifest too large");
  Bytes bytes(body.begin(),body.end());
  m.assets = std::move(assets); m.generation = std::move(gen); out = std::move(bytes);
  error.clear(); return true;
}

bool portable_parse_manifest(const Bytes& bytes,const std::string& expected,PortableManifest& out,std::string& error) {
  if (!digest(expected) || bytes.empty() || bytes.size() > kPortableMaxManifestBytes)
    return fail(error,"Invalid portable manifest size or expected generation");
  const View all(reinterpret_cast<const char*>(bytes.data()),bytes.size());
  View rest=all, v, a, b;
  PortableManifest m;
  if (!line(rest,v) || v != "TWILLMOVE-MANIFEST 1" || !line(rest,v) || !take_prefix(v,"song ") || !split(v,a,b) ||
      !decimal(a,kPortableMaxSongBytes,m.song_bytes) || m.song_bytes<8 || !digest(b))
    return fail(error,"Invalid portable manifest header or song");
  m.song_sha256 = std::string(b);
  uint64_t count = 0;
  if (!line(rest,v) || !take_prefix(v,"assets ") || !decimal(v,kPortableMaxAssets,count))
    return fail(error,"Invalid portable asset count");
  m.assets.reserve(size_t(count));
  for (uint64_t i=0; i<count; ++i) {
    uint64_t n=0;
    if (!line(rest,v) || !take_prefix(v,"asset ") || !split(v,a,b) || !token(a) ||
        !decimal(b,kPortableMaxAssetBytes,n) || !n || (!m.assets.empty() && !(View(m.assets.back().token)<a)))
      return fail(error,"Invalid, unsorted or duplicate portable asset record");
    m.assets.push_back({std::string(a),n});
  }
  const size_t signed_bytes = all.size()-rest.size();
  if (!line(rest,v) || !take_prefix(v,"generation ") || !rest.empty() || v!=expected ||
      portable_sha256(bytes.data(),signed_bytes)!=expected)
    return fail(error,"Portable manifest generation mismatch or trailing data");
  if (!manifest_fields(m,error)) return false;
  m.generation = expected;
  out=std::move(m); error.clear(); return true;
}

bool portable_source_supported(const Bytes& b,std::string& error) {
  if (b.size()<8 || b.size()>kPortableMaxSongBytes) return fail(error,"Legacy source is outside the portable size limit");
  const auto format=le32(b.data()+4);
  if ((!tag(b.data(),"TWIL") && !(format==kProjectFormatLegacy && tag(b.data(),"FLUO"))) ||
      (format!=kProjectFormatLegacy && format!=kProjectFormatRouting && format!=kProjectFormatFill && format!=kProjectFormatActions && format!=kProjectFormatGrain))
    return fail(error,"Unsupported project source for portable conversion");
  size_t tracks=0, clips=0, chunks=0;
  bool project=false, routing=false, fill=false, actions=false, grain=false;
  for (size_t off=8;off<b.size();) {
    if (++chunks>1100 || b.size()-off<10) return fail(error,"Invalid or excessive legacy source chunks");
    const auto* type=b.data()+off;
    const size_t n=le32(type+4); off+=8;
    if (n<2 || n>b.size()-off) return fail(error,"Truncated legacy source chunk");
    const auto* data=b.data()+off; const auto version=le16(data);
    if (tag(type,"PLUG"))
      return fail(error,n<3?"Legacy source contains a plugin":"Track "+std::to_string(size_t(data[2])+1)+": external plugin source");
    if (tag(type,"TRAK")) {
      if (++tracks>kMaxTracks || n<9 || !version || version>(format==kProjectFormatGrain ? 16 : 15)) return fail(error,"Unsupported legacy track for portable conversion");
      const size_t name=le16(data+2);
      if (name>n-9) return fail(error,"Truncated legacy track header");
      if (data[8+name]>2) return fail(error,"Track "+std::to_string(tracks)+": external plugin or unknown instrument");
    } else if (tag(type,"GRNE")) {
      if (format!=kProjectFormatGrain || grain || n!=3 || version!=1)
        return fail(error,"Unsupported grain data for portable conversion");
      grain=true;
    } else if (tag(type,"PROJ")) {
      if (project || !version || version>12) return fail(error,"Unsupported legacy project version for portable conversion");
      project=true;
    } else if (tag(type,"CLIP") || tag(type,"SCLP")) {
      if (++clips>1024 || !version || version>3) return fail(error,"Unsupported legacy clip for portable conversion");
    } else if (tag(type,"SESS") || tag(type,"SONG")) {
      if (version!=1) return fail(error,"Unsupported legacy Session or Song data for portable conversion");
    } else if (tag(type,"ROUT")) {
      if (format==kProjectFormatLegacy || routing || !supported_mix_routing_chunk(version))
        return fail(error,"Unsupported project routing for portable conversion");
      routing=true;
    } else if (tag(type,"FILL")) {
      if (format<kProjectFormatFill || fill || version!=1)
        return fail(error,"Unsupported Fill data for portable conversion");
      fill=true;
    } else if (tag(type,"ACTN")) {
      if ((format!=kProjectFormatActions && format!=kProjectFormatGrain) || actions || version!=1)
        return fail(error,"Unsupported Arrangement actions for portable conversion");
      actions=true;
    } else return fail(error,"Unknown source chunk cannot be included in a portable project");
    off+=n;
  }
  if (!project) return fail(error,"Legacy source has no project header");
  if (format!=kProjectFormatLegacy) {
    // Do not flatten a malformed required feature. The native parser verifies
    // the full bounded ROUT/FILL payloads and every authored owner.
    if (format==kProjectFormatRouting && !routing) return fail(error,"Missing required project mix routing");
    if (format==kProjectFormatFill && !fill) return fail(error,"Missing required Fill layout");
    Project checked;
    SessionFileLayout layout;
    if (!load_project(b.data(),b.size(),checked,error,&layout)) return false;
  }
  error.clear(); return true;
}

bool portable_references(const Project& p,std::vector<PortableReference>& out,std::string& error) {
  if (p.tracks.size()>kMaxTracks) return fail(error,"Portable project has too many tracks");
  if (!valid_mix_routing(p) || !valid_insert_fx(p)) return fail(error,"Invalid portable mixer routing or insert settings");
  std::vector<PortableReference> refs;
  for (size_t i=0; i<p.tracks.size(); ++i) {
    const auto& t = p.tracks[i];
    if (t.instrument != InstrumentType::Macro && t.instrument != InstrumentType::Sampler && t.instrument != InstrumentType::MidiOut)
      return fail(error,track_where(p,i)+": external plugin or unknown instrument is not portable");
#if TWILL_PLUGINS
    if (!t.plugin.id.empty() || !t.plugin.path.empty() || !t.plugin.name.empty() || t.plugin.slot || !t.plugin.state.empty())
      return fail(error,track_where(p,i)+": external plugin state is not portable");
#endif
    if (t.sampler.mode != SamplerMode::Single && t.sampler.mode != SamplerMode::Slice && t.sampler.mode != SamplerMode::Kit &&
        t.sampler.mode != SamplerMode::Grain)
      return fail(error,track_where(p,i)+": Multi or unknown sampler mode is not portable");
    if (!t.sampler.preset.empty()) return fail(error,track_where(p,i)+": a multisample preset is not portable");
    for (int slot=-1; slot<kKitSlots; ++slot) {
      const auto& path = slot < 0 ? t.sampler.sample : t.sampler.kit[slot].sample;
      if (path.empty()) continue;
      if (!basic_path(path)) return fail(error,track_where(p,i)+": invalid sample source path");
      refs.push_back({i,slot,path});
    }
  }
  out=std::move(refs); error.clear(); return true;
}

bool portable_rewrite(const Project& source,const std::map<std::string,std::string>& by_path,Project& out,std::string& error) {
  std::vector<PortableReference> refs;
  if (!portable_references(source,refs,error)) return false;
  std::set<View> visited;
  for (const auto& r : refs) {
    const auto it = by_path.find(r.path);
    if (it==by_path.end() || !token(it->second)) return fail(error,ref_where(source,r)+": no verified portable asset");
    visited.insert(it->first);
  }
  if (visited.size()!=by_path.size()) return fail(error,"Source map has an unreferenced sample");
  Project copy=source;
  for (const auto& r:refs) {
    auto& s=copy.tracks[r.track].sampler;
    (r.slot<0?s.sample:s.kit[r.slot].sample) = by_path.at(r.path);
  }
  out=std::move(copy); error.clear(); return true;
}

bool portable_verify_project(const Project& p,const PortableManifest& m,std::string& error) {
  if (!manifest_fields(m,error)) return false;
  std::vector<PortableReference> refs;
  if (!portable_references(p,refs,error)) return false;
  std::set<View> expected,seen;
  for (const auto& a:m.assets) expected.insert(a.token);
  for (const auto& r:refs) {
    if (!token(r.path) || !expected.count(r.path)) return fail(error,ref_where(p,r)+": sample not in this manifest");
    seen.insert(r.path);
  }
  if (expected.size()!=seen.size()) return fail(error,"Manifest lists an unreferenced sample");
  error.clear(); return true;
}

namespace {
// Legacy TWIL deliberately tolerates unknown chunks, instruments and future field tails. A
// self-contained container cannot silently discard them: they could reference unlisted media.
bool portable_envelope(const Bytes& b,std::string& error) {
  if (b.size()<8 || !tag(b.data(),"TWIL")) return fail(error,"Unsupported portable song header");
  const auto format=le32(b.data()+4);
  if (format!=kProjectFormatLegacy && format!=kProjectFormatRouting && format!=kProjectFormatFill && format!=kProjectFormatActions && format!=kProjectFormatGrain)
    return fail(error,"Unsupported portable song format");
  size_t tracks=0, clips=0, projects=0, layouts=0, chains=0, routings=0, fills=0, actions=0, grains=0;
  for (size_t off=8; off<b.size();) {
    if (b.size()-off<10) return fail(error,"Truncated portable song chunk");
    const auto* type=b.data()+off;
    const size_t n=le32(type+4); off+=8;
    if (n<2 || n>b.size()-off) return fail(error,"Invalid portable song chunk size");
    const auto* payload=b.data()+off; const auto ver=le16(payload);
    if (tag(type,"PLUG")) {
      return fail(error,n>=3 ? "Track "+std::to_string(size_t(payload[2])+1)+": plugin chunk is not portable"
                             : "External plugin chunk is not portable");
    } else if (tag(type,"TRAK")) {
      if (++tracks>kMaxTracks || (ver!=14 && ver!=15 && !(ver==16 && format==kProjectFormatGrain)) || n<9) return fail(error,"Unsupported portable track");
      const size_t name_size=le16(payload+2);
      if (name_size>n-9) return fail(error,"Truncated portable track header");
      if (payload[8+name_size]>2) return fail(error,"Track "+std::to_string(tracks)+": external plugin or unknown instrument");
    } else if (tag(type,"GRNE")) {
      if (format!=kProjectFormatGrain || ++grains!=1 || n!=3 || ver!=1)
        return fail(error,"Unsupported portable grain data");
    } else if (tag(type,"PROJ")) {
      if (++projects!=1 || ver<10 || ver>12) return fail(error,"Unsupported portable project header");
    } else if (tag(type,"CLIP") || tag(type,"SCLP")) {
      if (++clips>1024 || (ver!=2 && ver!=3)) return fail(error,"Unsupported portable clip version or count");
    } else if (tag(type,"SESS")) {
      if (++layouts!=1 || ver!=1) return fail(error,"Unsupported portable Session layout");
    } else if (tag(type,"SONG")) {
      if (++chains!=1 || ver!=1) return fail(error,"Unsupported portable Song chain");
    } else if (tag(type,"ROUT")) {
      if (format==kProjectFormatLegacy || ++routings!=1 || !supported_mix_routing_chunk(ver))
        return fail(error,"Unsupported portable mix routing");
    } else if (tag(type,"FILL")) {
      if (format<kProjectFormatFill || ++fills!=1 || ver!=1) return fail(error,"Unsupported portable Fill layout");
    } else if (tag(type,"ACTN")) {
      if ((format!=kProjectFormatActions && format!=kProjectFormatGrain) || ++actions!=1 || ver!=1)
        return fail(error,"Unsupported portable Arrangement actions");
    } else {
      return fail(error,"Unknown portable song chunk");
    }
    off+=n;
  }
  if (format==kProjectFormatRouting && routings!=1) return fail(error,"Missing required portable mix routing");
  if (format==kProjectFormatFill && fills!=1) return fail(error,"Missing required portable Fill layout");
  if (format==kProjectFormatActions && actions!=1) return fail(error,"Missing required Arrangement actions");
  return projects==1 || fail(error,"Missing portable project header");
}

// Keep sane bounds on producer-controlled counts and timeline arithmetic, including notes and
// clips orphaned from the currently playing scene. Shared clip references across tracks are valid.
bool portable_music(const Project& p, std::string& error) {
  constexpr int32_t tick_limit=1<<28;  // leaves room for bar rounding, offsets and note ends
  if (!valid_actions(p.actions)) return fail(error,"Invalid portable Arrangement actions");
  if (p.tracks.empty()) return fail(error,"Portable song needs at least one track");
  if (!std::isfinite(p.tempo) || p.tempo<=0 || p.tempo>2000 ||
      p.loop_start<0 || p.loop_start>tick_limit || p.loop_end<0 || p.loop_end>tick_limit)
    return fail(error,"Invalid portable song timing");
  std::set<ClipId> clips;
  size_t note_count=0, point_count=0, placement_count=0;
  for (const auto& c:p.clips) {
    if (!c.id || !clips.insert(c.id).second || c.track<0 || size_t(c.track)>=p.tracks.size() ||
        c.length<=0 || c.length>tick_limit) return fail(error,"Invalid portable clip ID, track or length");
    note_count+=c.notes.size();
    if (note_count>131072) return fail(error,"Portable song note limit");
    std::set<uint32_t> ids;
    for (const auto& n:c.notes) {
      if (!n.id || !ids.insert(n.id).second || n.pitch>127 || n.velocity>127 || n.probability>100 ||
          n.start<0 || n.start>tick_limit || n.length<=0 || n.length>tick_limit)
        return fail(error,"Invalid portable note ID, timing or value");
      for (size_t i=0;i<n.num_locks;++i)
        if (!std::isfinite(n.locks[i].value)) return fail(error,"Invalid portable step lock");
    }
    // next_note_id may have gaps after deletes/undo; only collisions are invalid.
    if (!c.next_note_id || ids.count(c.next_note_id)) return fail(error,"Invalid next portable note ID");
    for (const auto& lane:c.lanes) {
      point_count+=lane.points.size();
      if (point_count>131072) return fail(error,"Portable song automation limit");
      for (const auto& pt:lane.points) if (!std::isfinite(pt.value) || pt.tick<0 || pt.tick>tick_limit)
        return fail(error,"Invalid portable automation");
    }
  }
  // Session-only clips intentionally need not advance the legacy Arrangement counter.
  // EditHistory::reserve_clip_id starts there and skips occupied IDs on the next edit.
  if (!p.next_clip_id) return fail(error,"Invalid next portable clip ID");
  for (const auto& t:p.tracks) {
    placement_count+=t.arrangement.size();
    if (placement_count>16384) return fail(error,"Portable song placement limit");
    for (const auto& place:t.arrangement)
      if (!clips.count(place.clip_id) || place.start<0 || place.start>tick_limit || place.offset<0 ||
          place.offset>tick_limit || place.length<=0 || place.length>tick_limit)
        return fail(error,"Invalid portable Arrangement placement");
  }
  return true;
}
}  // namespace

bool portable_check_song(const Bytes& bytes,const PortableManifest& manifest,Project& out,
                         SessionFileLayout& session,std::string& error) {
  if (bytes.size()>kPortableMaxSongBytes || bytes.size()!=manifest.song_bytes || !digest(manifest.song_sha256) ||
      portable_sha256(bytes.data(),bytes.size())!=manifest.song_sha256)
    return fail(error,"Portable song size or digest mismatch");
  if (!portable_envelope(bytes,error)) return false;
  Project p; SessionFileLayout layout;
  if (!load_project(bytes.data(),bytes.size(),p,error,&layout) || !portable_verify_project(p,manifest,error) ||
      !portable_music(p,error)) return false;
  // Exact round-trip with THIS file's layout, not a live SessionGrid. This detects any normalization
  // or ignored tail without changing the legacy reader or duplicating the note/lane encoding.
  if (save_project(p,&layout)!=bytes) return fail(error,"Unsupported or noncanonical portable song data");
  out=std::move(p); session=std::move(layout); error.clear(); return true;
}

namespace {
constexpr size_t kMaxMetaBytes=256u<<10;
constexpr size_t kMaxMetaRecords=128;

bool budget(PortableAudioInfo& i, size_t encoded, std::string& error) {
  if (i.rate<8000 || i.rate>192000 || !i.channels || i.channels>2 || !i.frames || i.frames>uint64_t(192000)*300)
    return fail(error,"Unsupported sample rate, channels or duration (8-192 kHz, mono/stereo)");
  // Match Sample.cpp exactly: int(double(read)/(double(rate)/48000)), not integer rounding.
  const auto out_frames=uint64_t(double(i.frames)/(double(i.rate)/48000));
  if (!out_frames || out_frames>uint64_t(48000)*300) return fail(error,"Portable sample duration limit");
  i.pcm_bytes=out_frames*i.channels*2;
  const uint64_t source_floats=i.frames*i.channels*sizeof(float);
  const uint64_t scratch=(i.rate==48000?0:out_frames*i.channels*sizeof(float));
  // encoded + raw + in + optional resample buffer + kept PCM + onset/decoder metadata headroom.
  if (encoded+source_floats*2+scratch+i.pcm_bytes+out_frames/8+(2u<<20)>kPortableMaxDecodePeak)
    return fail(error,"Portable sample exceeds decode memory limit");
  return true;
}

bool physical_list(const uint8_t* p, size_t n) {
  if (n<4) return false;
  if (!tag(p,"INFO") && !tag(p,"adtl")) return true;  // not a LIST type interpreted by dr_wav
  size_t count=0;
  for (size_t pos=4;pos<n;) {
    if (++count>kMaxMetaRecords || n-pos<8) return false;
    const uint8_t* type=p+pos; const size_t sub=le32(type+4); pos+=8;
    if (sub>n-pos || (tag(p,"adtl") &&
        (((tag(type,"labl") || tag(type,"note")) && sub<4) || (tag(type,"ltxt") && sub<20)))) return false;
    pos+=sub;
    if ((sub&1) && pos<n) ++pos;
  }
  return true;
}

// Count RIFF/FORM chunks in their physical buffer. dr_wav tolerates missing tails (and for AIFF
// trusts COMM.nFrames); comparing its result to an exhausted physical data chunk is essential.
bool wave_envelope(const Bytes& b, bool aiff, uint64_t& frames, uint32_t& declared_channels,
                   uint32_t& declared_rate, std::string& error) {
  if (b.size()<12 || size_t(aiff?be32(b.data()+4):le32(b.data()+4))!=b.size()-8)
    return fail(error,"Truncated WAV/AIFF container");
  bool fmt=false,data=false;
  size_t sample_bytes=0,block=0,meta=0,count=0;
  uint64_t advertised=0;
  for (size_t off=12;off<b.size();) {
    if (b.size()-off<8 || ++count>kMaxMetaRecords) return fail(error,"Invalid WAV/AIFF chunk table");
    const auto* id=b.data()+off;
    const size_t n=aiff?be32(id+4):le32(id+4); off+=8;
    if (n>b.size()-off) return fail(error,"Truncated WAV/AIFF chunk");
    const auto* p=b.data()+off;
    if (!aiff && tag(id,"fmt ")) {
      if (fmt || n<16 || n>64) return fail(error,"Invalid WAV format block");
      uint16_t codec=le16(p);
      if (codec==0xfffe) {
        constexpr uint8_t tail[12] = {0,0,16,0,128,0,0,170,0,56,155,113};
        if (n<40 || le16(p+16)!=22 || le16(p+26)!=0 || std::memcmp(p+28,tail,12)!=0)
          return fail(error,"Unsupported extensible WAV format");
        codec=le16(p+24);
      }
      declared_channels=le16(p+2); declared_rate=le32(p+4);
      const uint32_t bits=le16(p+14); block=le16(p+12);
      if ((!declared_channels || declared_channels>2) ||
          !((codec==1 && (bits==8||bits==16||bits==24||bits==32)) || (codec==3 && bits==32)) ||
          block!=declared_channels*(bits/8) || uint64_t(declared_rate)*block!=le32(p+8))
        return fail(error,"Portable WAV needs mono/stereo PCM or float32");
      fmt=true;
    } else if (aiff && tag(id,"COMM")) {
      const bool aifc=tag(b.data()+8,"AIFC");
      if (fmt || (aifc ? n<24 || n>288 : n!=18)) return fail(error,"Invalid AIFF format block");
      declared_channels=be16(p); advertised=be32(p+2);
      const unsigned bits=be16(p+6);
      if (!declared_channels || declared_channels>2 || !advertised || !(bits==8||bits==16||bits==24||bits==32) ||
          (aifc && !(tag(p+18,"NONE") || tag(p+18,"sowt") || (bits==32 && (tag(p+18,"fl32")||tag(p+18,"FL32"))))))
        return fail(error,"Portable AIFF needs mono/stereo PCM or float32");
      block=declared_channels*(bits/8); fmt=true;
    } else if (!aiff && tag(id,"data")) {
      if (data || !n) return fail(error,"Missing or repeated WAV audio");
      sample_bytes=n; data=true;
    } else if (aiff && tag(id,"SSND")) {
      if (data || n<8 || be32(p)>n-8) return fail(error,"Invalid AIFF sound block");
      sample_bytes=n-8-be32(p); data=true;
    } else {
      if (n>kMaxMetaBytes-meta) return fail(error,"Portable audio metadata limit");
      meta+=n;
      // The production decoder reads WAV metadata. Walk nested counts before it can size buffers.
      if (!aiff && ((tag(id,"smpl") && (n<36 || le32(p+28)>kMaxMetaRecords ||
          36+uint64_t(le32(p+28))*24+le32(p+32)!=n)) ||
          (tag(id,"cue ") && (n<4 || le32(p)>kMaxMetaRecords || 4+uint64_t(le32(p))*24!=n)) ||
          (tag(id,"LIST") && !physical_list(p,n)) || (tag(id,"bext") && n<602) ||
          (tag(id,"inst") && n<7) || (tag(id,"acid") && n<24) ||
          (tag(id,"fact") && n<4)))
        return fail(error,"Invalid portable WAV metadata");
    }
    off+=n;
    if ((n&1) && off<b.size()) ++off;
  }
  if (!fmt || !data || !block || !sample_bytes || sample_bytes%block)
    return fail(error,"Incomplete portable PCM frames");
  frames=sample_bytes/block;
  if (aiff && frames!=advertised) return fail(error,"AIFF frame count does not match its sound block");
  return true;
}

bool flac_envelope(const Bytes& b, PortableAudioInfo& i,std::string& error) {
  size_t at=4, records=0, meta=0; bool last=false;
  while (!last) {
    if (++records>kMaxMetaRecords || b.size()-at<4) return fail(error,"Invalid FLAC metadata table");
    const uint8_t* h=b.data()+at;
    last=(h[0]&128)!=0; const unsigned type=h[0]&127;
    const size_t n=(size_t(h[1])<<16)|(size_t(h[2])<<8)|h[3]; at+=4;
    if (type==127 || n>b.size()-at || n>kMaxMetaBytes-meta) return fail(error,"Truncated or excessive FLAC metadata");
    meta+=n;
    if (records==1) {
      if (type!=0 || n!=34) return fail(error,"Missing FLAC STREAMINFO");
      const auto* p=b.data()+at;
      const auto min_block=be16(p),max_block=be16(p+2);
      if (min_block<16 || max_block<min_block) return fail(error,"Invalid FLAC block sizes");
      i.rate=(uint32_t(p[10])<<12)|(uint32_t(p[11])<<4)|(p[12]>>4);
      i.channels=((p[12]>>1)&7)+1;
      const unsigned bits=(((p[12]&1)<<4)|(p[13]>>4))+1;
      i.frames=(uint64_t(p[13]&15)<<32)|be32(p+14);
      if (bits<4 || bits>32) return fail(error,"Unsupported FLAC precision");
    } else if (type==0) {
      return fail(error,"Duplicate FLAC STREAMINFO");
    }
    at+=n;
  }
  return (b.size()-at>=2 && b[at]==0xff && (b[at+1]&0xfe)==0xf8) || fail(error,"Missing FLAC audio frames");
}

// Do an actual, bounded *decode*: upstream's normal reader accepts partial audio if a few frames
// survived. A positive return by itself is not a successful portability check. Use f32, like the
// production decoder, to catch malformed floating-point WAV/AIFF before it reaches resampling.
template<class Read> bool read_frames(const PortableAudioInfo& i,Read&& read,bool check_finite,std::string& error) {
  std::array<float,1024*2> block;
  for (uint64_t left=i.frames;left;) {
    const auto request=std::min<uint64_t>(left,1024);
    if (read(request,block.data())!=request) return fail(error,"Portable sample is truncated or undecodable");
    if (check_finite && !std::all_of(block.begin(),block.begin()+size_t(request*i.channels),
                                     [](float v){return std::isfinite(v);}))
      return fail(error,"Portable sample contains non-finite audio");
    left-=request;
  }
  return true;
}
}  // namespace

bool portable_inspect_audio(const Bytes& b,PortableAudioInfo& out,std::string& error) {
  if (b.size()<12 || b.size()>kPortableMaxAssetBytes) return fail(error,"Invalid portable audio file size");
  PortableAudioInfo i;
  if (tag(b.data(),"fLaC")) {
    i.extension="flac";
    if (!flac_envelope(b,i,error) || !budget(i,b.size(),error)) return false;
    drflac* f=drflac_open_memory(b.data(),b.size(),nullptr);
    if (!f) return fail(error,"Portable FLAC decoder could not open sample");
    const bool header=f->sampleRate==i.rate && f->channels==i.channels && f->totalPCMFrameCount==i.frames;
    const bool ok=header && read_frames(i,[&](uint64_t n,float* buf){return drflac_read_pcm_frames_f32(f,n,buf);},
                                      false,error);
    // STREAMINFO with too small a count must not silently drop actual audio.
    float more[2]; const bool extra=ok && drflac_read_pcm_frames_f32(f,1,more)!=0;
    drflac_close(f);
    if (!header || extra) return fail(error,"FLAC frame count disagrees with STREAMINFO");
    if (!ok) return false;
  } else {
    const bool aiff=tag(b.data(),"FORM") && (tag(b.data()+8,"AIFF") || tag(b.data()+8,"AIFC"));
    if (!aiff && !(tag(b.data(),"RIFF") && tag(b.data()+8,"WAVE")))
      return fail(error,"Portable audio must be WAV, AIFF or native FLAC");
    i.extension=aiff?"aiff":"wav";
    uint64_t physical=0; uint32_t channels=0,rate=0;
    if (!wave_envelope(b,aiff,physical,channels,rate,error)) return false;
    drwav w;
    if (!drwav_init_memory(&w,b.data(),b.size(),nullptr)) return fail(error,"Portable WAV/AIFF decoder could not open sample");
    i.rate=w.sampleRate; i.channels=w.channels; i.frames=w.totalPCMFrameCount;
    const bool header=i.channels==channels && (aiff || i.rate==rate) && i.frames==physical &&
                      (w.translatedFormatTag==DR_WAVE_FORMAT_PCM || w.translatedFormatTag==DR_WAVE_FORMAT_IEEE_FLOAT);
    const bool ok=header && budget(i,b.size(),error) &&
                  read_frames(i,[&](uint64_t n,float* buf){return drwav_read_pcm_frames_f32(&w,n,buf);},
                              w.translatedFormatTag==DR_WAVE_FORMAT_IEEE_FLOAT,error);
    drwav_uninit(&w);
    if (!header) return fail(error,"WAV/AIFF frame declaration disagrees with physical audio");
    if (!ok) return false;
  }
  out=std::move(i); error.clear(); return true;
}

}  // namespace twill
