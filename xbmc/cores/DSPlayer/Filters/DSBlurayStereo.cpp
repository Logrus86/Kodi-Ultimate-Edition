/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#if HAS_DS_PLAYER && defined(HAVE_LIBBLURAY)

#include "DSBlurayStereo.h"

#include "utils/StringUtils.h"
#include "utils/log.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

#include <libbluray/bluray.h>
#include <libbluray/filesystem.h>

namespace
{
//! A source packet: a four byte arrival time stamp, then the transport stream packet
constexpr int64_t PACKET = 192;
//! A decrypting file handle reads whole aligned units, from their start
constexpr int64_t UNIT = 6144;
//! Packets looked through at a time for the PAT and PMT, or for a picture's start
constexpr uint32_t LOOK_PACKETS = 1024;
//! What is read from the file in one go, about a megabyte, and served to the reads that follow
constexpr int64_t READ_AHEAD = 170 * UNIT;
//! How far into a play item its streams' start is looked for, about 3 MB
constexpr uint32_t START_PACKETS = 16384;
//! Most of a play item's end looked through for its streams' end, about 25 MB
constexpr uint32_t END_PACKETS = 131072;
//! How long before a play item's OUT time its streams' end is looked for, 45 kHz
constexpr uint32_t END_LOOKBACK = 45000;
constexpr uint8_t STREAM_TYPE_MVC = 0x20;
constexpr int64_t TIMESTAMP_MASK = (int64_t{1} << 33) - 1;
constexpr size_t NO_CLIP = std::numeric_limits<size_t>::max();

uint16_t Be16(const uint8_t* p)
{
  return static_cast<uint16_t>((p[0] << 8) | p[1]);
}

uint32_t Be32(const uint8_t* p)
{
  return (static_cast<uint32_t>(p[0]) << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}

uint16_t Pid(const uint8_t* packet)
{
  return static_cast<uint16_t>(((packet[5] & 0x1F) << 8) | packet[6]);
}

bool StartsUnit(const uint8_t* packet)
{
  return (packet[5] & 0x40) != 0;
}

//! Where a packet's payload starts, 0 when it has none
size_t Payload(const uint8_t* packet)
{
  const uint8_t control = (packet[7] >> 4) & 3;
  if (!(control & 1))
    return 0;

  const size_t start = (control & 2) ? 9 + packet[8] : 8;
  return start < PACKET ? start : 0;
}

//! Where the section a packet starts begins, 0 when it starts none
size_t SectionStart(const uint8_t* packet)
{
  const size_t payload = Payload(packet);
  if (!payload || !StartsUnit(packet))
    return 0;

  const size_t start = payload + 1 + packet[payload];
  return start + 3 <= PACKET ? start : 0;
}

//! The streams libbluray's m2ts_filter cuts at the IN and OUT times: video, audio, subtitles
//! and menus
bool IsCut(uint16_t pid)
{
  return pid == 0x1011 || (pid >= 0x1100 && pid <= 0x111F) || (pid >= 0x1200 && pid <= 0x121F) ||
         (pid >= 0x1400 && pid <= 0x141F);
}

//! Subtitles and menus, which stop before a unit at the OUT time where video and audio play it
bool IsSubtitleOrMenu(uint16_t pid)
{
  return (pid >= 0x1200 && pid <= 0x121F) || (pid >= 0x1400 && pid <= 0x141F);
}

int64_t ReadTimestamp(const uint8_t* p)
{
  return (int64_t{p[0] & 0x0E} << 29) | (int64_t{p[1]} << 22) | (int64_t{p[2] & 0xFE} << 14) |
         (int64_t{p[3]} << 7) | (p[4] >> 1);
}

void MoveTimestamp(uint8_t* p, int64_t offset)
{
  const int64_t moved = (ReadTimestamp(p) + offset) & TIMESTAMP_MASK;
  p[0] = static_cast<uint8_t>((p[0] & 0xF1) | ((moved >> 29) & 0x0E));
  p[1] = static_cast<uint8_t>(moved >> 22);
  p[2] = static_cast<uint8_t>(((moved >> 14) & 0xFE) | (p[2] & 0x01));
  p[3] = static_cast<uint8_t>(moved >> 7);
  p[4] = static_cast<uint8_t>(((moved << 1) & 0xFE) | (p[4] & 0x01));
}

//! The PTS of the PES a packet starts, -1 when it has none, as libbluray's m2ts_filter reads it
int64_t PesPts(const uint8_t* packet)
{
  const size_t payload = Payload(packet);
  if (!payload || !StartsUnit(packet) || payload + 14 > PACKET)
    return -1;

  const uint8_t* pes = packet + payload;
  if (pes[0] || pes[1] || pes[2] != 1 || pes[3] == 0xBF || !(pes[7] & 0x80))
    return -1;
  return ReadTimestamp(pes + 9);
}

//! Moves the PCR and the PES timestamps a packet carries
void MoveTimestamps(uint8_t* packet, int64_t offset)
{
  // PCR in the adaptation field: 33 bits of base, 6 reserved, 9 of extension
  if ((packet[7] & 0x20) && packet[8] >= 7 && (packet[9] & 0x10))
  {
    uint8_t* pcr = packet + 10;
    const int64_t base = (int64_t{pcr[0]} << 25) | (int64_t{pcr[1]} << 17) |
                         (int64_t{pcr[2]} << 9) | (int64_t{pcr[3]} << 1) | (pcr[4] >> 7);
    const int64_t moved = (base + offset) & TIMESTAMP_MASK;
    pcr[0] = static_cast<uint8_t>(moved >> 25);
    pcr[1] = static_cast<uint8_t>(moved >> 17);
    pcr[2] = static_cast<uint8_t>(moved >> 9);
    pcr[3] = static_cast<uint8_t>(moved >> 1);
    pcr[4] = static_cast<uint8_t>(((moved & 1) << 7) | (pcr[4] & 0x7F));
  }

  const size_t payload = Payload(packet);
  if (!payload || !StartsUnit(packet) || payload + 9 > PACKET)
    return;

  uint8_t* pes = packet + payload;
  if (pes[0] || pes[1] || pes[2] != 1)
    return;

  switch (pes[3])
  {
    // Streams without the optional PES header
    case 0xBC:
    case 0xBE:
    case 0xBF:
    case 0xF0:
    case 0xF1:
    case 0xF2:
    case 0xF8:
    case 0xFF:
      return;
    default:
      break;
  }

  const uint8_t flags = pes[7] >> 6;
  if ((flags & 2) && payload + 14 <= PACKET)
    MoveTimestamp(pes + 9, offset);
  if (flags == 3 && payload + 19 <= PACKET)
    MoveTimestamp(pes + 14, offset);
}

//! CRC-32/MPEG-2, which a PSI section ends with
uint32_t Crc32(const uint8_t* data, size_t size)
{
  static const std::array<uint32_t, 256> table = []
  {
    std::array<uint32_t, 256> entries{};
    for (uint32_t i = 0; i < 256; ++i)
    {
      uint32_t crc = i << 24;
      for (int bit = 0; bit < 8; ++bit)
        crc = (crc & 0x80000000) ? (crc << 1) ^ 0x04C11DB7 : crc << 1;
      entries[i] = crc;
    }
    return entries;
  }();

  uint32_t crc = 0xFFFFFFFF;
  for (size_t i = 0; i < size; ++i)
    crc = (crc << 8) ^ table[((crc >> 24) ^ data[i]) & 0xFF];
  return crc;
}

std::vector<uint8_t> ReadDiscFile(BLURAY* bd, const std::string& path)
{
  void* data = nullptr;
  int64_t size = 0;
  if (!bd_read_file(bd, path.c_str(), &data, &size) || !data)
    return {};

  const auto* bytes = static_cast<const uint8_t*>(data);
  std::vector<uint8_t> file(bytes, bytes + size);
  free(data);
  return file;
}

std::vector<uint8_t> ReadPlaylist(BLURAY* bd, uint32_t playlist)
{
  std::vector<uint8_t> mpls =
      ReadDiscFile(bd, StringUtils::Format("BDMV\\PLAYLIST\\{:05}.mpls", playlist));
  if (mpls.size() < 40 || std::memcmp(mpls.data(), "MPLS", 4) != 0)
    return {};
  return mpls;
}

/*!
 * \brief An entry of the ExtensionData of a playlist or a clip info
 * \param start where the ExtensionData starts, as the file's header gives it
 * \return the entry's data and length, nullptr when there is no such entry
 */
std::pair<const uint8_t*, size_t> Extension(const std::vector<uint8_t>& file,
                                            size_t start,
                                            uint16_t id1,
                                            uint16_t id2)
{
  if (start == 0 || start + 12 > file.size() || Be32(&file[start]) == 0)
    return {nullptr, 0};

  // Length, data block address, 3 reserved bytes and the entry count, then entries of ID1, ID2,
  // address and length
  const unsigned int entries = file[start + 11];
  for (unsigned int i = 0; i < entries; ++i)
  {
    const size_t entry = start + 12 + i * 12;
    if (entry + 12 > file.size())
      break;
    if (Be16(&file[entry]) != id1 || Be16(&file[entry + 2]) != id2)
      continue;

    const size_t at = start + Be32(&file[entry + 4]);
    const size_t length = Be32(&file[entry + 8]);
    if (at + length > file.size())
      break;
    return {file.data() + at, length};
  }
  return {nullptr, 0};
}

struct PlayItem
{
  std::string clip;
  bool angles;
  uint8_t connection;
  uint8_t stc;
  uint32_t in; //!< 45 kHz
  uint32_t out;
};

//! The play items of a playlist, empty when the playlist is cut short
std::vector<PlayItem> PlayItems(const std::vector<uint8_t>& mpls)
{
  // PlayList: length, 2 reserved bytes, the PlayItem and SubPath counts, then PlayItems of
  // length, clip name, codec, flags, STC id, IN and OUT time
  size_t at = Be32(&mpls[8]);
  if (at + 10 > mpls.size())
    return {};

  std::vector<PlayItem> items;
  const unsigned int count = Be16(&mpls[at + 6]);
  at += 10;
  for (unsigned int i = 0; i < count; ++i)
  {
    if (at + 22 > mpls.size())
      return {};

    const uint8_t* item = &mpls[at];
    const uint16_t flags = Be16(item + 11);
    items.push_back({std::string(reinterpret_cast<const char*>(item + 2), 5), (flags & 0x10) != 0,
                     static_cast<uint8_t>(flags & 0x0F), item[13], Be32(item + 14),
                     Be32(item + 18)});
    at += 2 + Be16(item);
  }
  return items;
}

//! The clips of the MVC view, which the SubPath of type 8 in the playlist's extension data plays
std::vector<std::string> DependentClips(const std::vector<uint8_t>& mpls)
{
  std::vector<std::string> clips;
  const auto [data, length] = Extension(mpls, Be32(&mpls[16]), 2, 2);
  if (!data || length < 6)
    return clips;

  // Length and SubPath count, then SubPaths of length, a reserved byte, type, flags, a reserved
  // byte and SubPlayItem count, then SubPlayItems of length and clip name
  const uint8_t* end = data + length;
  const uint8_t* subPath = data + 6;
  for (unsigned int i = 0; i < Be16(data + 4) && subPath + 10 <= end; ++i)
  {
    if (subPath[5] == 8)
    {
      const uint8_t* item = subPath + 10;
      for (unsigned int j = 0; j < subPath[9] && item + 7 <= end; ++j)
      {
        clips.emplace_back(reinterpret_cast<const char*>(item + 2), 5);
        item += 2 + Be16(item);
      }
    }
    subPath += 4 + Be32(subPath);
  }
  return clips;
}

/*!
 * \brief The packet each extent of a clip starts at (ExtensionData ID1 2, ID2 4 of its clip
 *        info), then the clip's packet count
 * \return empty when the clip info gives no extents
 */
std::vector<uint32_t> Extents(const std::vector<uint8_t>& clpi)
{
  if (clpi.size() < 60 || std::memcmp(clpi.data(), "HDMV", 4) != 0)
    return {};

  const auto [data, length] = Extension(clpi, Be32(&clpi[24]), 2, 4);
  if (!data || length < 8)
    return {};

  const uint32_t count = Be32(data + 4);
  if (count == 0 || 8 + static_cast<size_t>(count) * 4 > length)
    return {};

  std::vector<uint32_t> extents(count + 1);
  for (uint32_t i = 0; i < count; ++i)
    extents[i] = Be32(data + 8 + 4 * i);
  // number_of_source_packets of ClipInfo
  extents[count] = Be32(&clpi[56]);
  return extents;
}

//! The EP map of a clip's first stream, as libbluray parses it
struct EntryPoints
{
  std::vector<uint32_t> coarseFine; //!< ref_to_EP_fine_id
  std::vector<uint32_t> coarsePts;
  std::vector<uint32_t> coarsePacket;
  std::vector<uint32_t> finePts;
  std::vector<uint32_t> finePacket;
};

EntryPoints ReadEntryPoints(const std::vector<uint8_t>& clpi)
{
  // CPI: length, then 12 reserved bits and the CPI type. The EP map that follows: a reserved byte
  // and the stream count, then for each stream its PID, 10 reserved bits, stream type (4),
  // coarse count (16), fine count (18), and where its map starts, from the EP map's start
  EntryPoints points;
  size_t cpi = Be32(&clpi[16]);
  if (cpi == 0 || cpi + 4 > clpi.size() || Be32(&clpi[cpi]) == 0)
  {
    // The dependent view's clip leaves its CPI empty and has the same in CPI_SS, ExtensionData
    // ID1 2, ID2 6, which libbluray reads as cpi_ss
    const auto [data, length] = Extension(clpi, Be32(&clpi[24]), 2, 6);
    if (!data || length < 4)
      return points;
    cpi = static_cast<size_t>(data - clpi.data());
    if (Be32(&clpi[cpi]) == 0)
      return points;
  }

  const size_t map = cpi + 6;
  if (map + 14 > clpi.size() || clpi[map + 1] == 0)
    return points;

  const uint8_t* entry = &clpi[map + 2];
  const uint64_t counts = (uint64_t{entry[2]} << 40) | (uint64_t{entry[3]} << 32) |
                          (uint64_t{entry[4]} << 24) | (uint64_t{entry[5]} << 16) |
                          (uint64_t{entry[6]} << 8) | entry[7];
  const uint32_t coarse = static_cast<uint32_t>((counts >> 18) & 0xFFFF);
  const uint32_t fine = static_cast<uint32_t>(counts & 0x3FFFF);
  const size_t stream = map + Be32(entry + 8);
  if (stream + 4 > clpi.size())
    return points;

  const size_t fineAt = stream + Be32(&clpi[stream]);
  if (stream + 4 + size_t{coarse} * 8 > clpi.size() || fineAt + size_t{fine} * 4 > clpi.size())
    return points;

  // Coarse entries: ref_to_EP_fine_id (18), PTS_EP_coarse (14), SPN_EP_coarse (32). Fine ones:
  // is_angle_change_point (1), I_end_position_offset (3), PTS_EP_fine (11), SPN_EP_fine (17)
  for (uint32_t i = 0; i < coarse; ++i)
  {
    const uint8_t* c = &clpi[stream + 4 + size_t{i} * 8];
    points.coarseFine.push_back(Be32(c) >> 14);
    points.coarsePts.push_back(Be32(c) & 0x3FFF);
    points.coarsePacket.push_back(Be32(c + 4));
  }
  for (uint32_t i = 0; i < fine; ++i)
  {
    const uint32_t f = Be32(&clpi[fineAt + size_t{i} * 4]);
    points.finePts.push_back((f >> 17) & 0x7FF);
    points.finePacket.push_back(f & 0x1FFFF);
  }
  return points;
}

//! libbluray's clpi_find_stc_spn: the first packet of an STC sequence of a clip
uint32_t StcPacket(const std::vector<uint8_t>& clpi, uint8_t stc)
{
  // SequenceInfo: length, a reserved byte and the ATC sequence count, then ATC sequences of first
  // packet, STC sequence count and offset id, then STC sequences of PCR PID, first packet,
  // presentation start and end
  size_t at = Be32(&clpi[8]);
  if (at + 6 > clpi.size())
    return 0;

  const unsigned int atcSequences = clpi[at + 5];
  at += 6;
  for (unsigned int i = 0; i < atcSequences && at + 6 <= clpi.size(); ++i)
  {
    const unsigned int stcSequences = clpi[at + 4];
    const unsigned int offset = clpi[at + 5];
    at += 6;
    if (stc >= offset && stc < offset + stcSequences)
    {
      const size_t sequence = at + size_t{stc - offset} * 14;
      return sequence + 6 <= clpi.size() ? Be32(&clpi[sequence + 2]) : 0;
    }
    at += size_t{stcSequences} * 14;
  }
  return 0;
}

/*!
 * \brief libbluray's clpi_lookup_spn: the packet of the entry point at or before a time, or of
 *        the first one after it
 * \param timestamp 45 kHz
 */
uint32_t LookupPacket(
    const EntryPoints& ep, uint32_t stcPacket, uint32_t packets, uint32_t timestamp, bool before)
{
  const int coarse = static_cast<int>(ep.coarsePts.size());
  const int fine = static_cast<int>(ep.finePts.size());
  if (coarse < 1 || fine < 1)
    return before ? 0 : packets;

  int ii = 0;
  int ref = 0;
  for (ii = 0; ii < coarse; ii++)
  {
    ref = static_cast<int>(ep.coarseFine[ii]);
    if (ep.coarsePacket[ii] >= stcPacket)
      break;
  }
  if (ii >= coarse || ref >= fine)
    return packets;

  int jj = 0;
  int end = 0;
  uint32_t pts = ((ep.coarsePts[ii] & ~1u) << 18) + (ep.finePts[ref] << 8);
  if (pts > timestamp && ii)
  {
    ii--;
    const uint32_t coarsePts = (ep.coarsePts[ii] & ~1u) << 18;
    const uint32_t coarsePacket = ep.coarsePacket[ii];
    end = std::min(static_cast<int>(ep.coarseFine[ii + 1]), fine);
    for (jj = static_cast<int>(ep.coarseFine[ii]); jj < end; jj++)
    {
      pts = coarsePts + (ep.finePts[jj] << 8);
      const uint32_t packet = (coarsePacket & ~0x1FFFFu) + ep.finePacket[jj];
      if (stcPacket >= packet && pts > timestamp)
        break;
    }
  }
  else
  {
    const int first = ii;
    for (ii = first; ii < coarse; ii++)
    {
      ref = static_cast<int>(ep.coarseFine[ii]);
      if (ref >= fine)
        break;
      pts = ((ep.coarsePts[ii] & ~1u) << 18) + (ep.finePts[ref] << 8);
      if (pts > timestamp)
        break;
    }
    // A time before the first entry point is the clip's start
    if (ii == 0)
      return 0;

    ii--;
    const uint32_t coarsePts = (ep.coarsePts[ii] & ~1u) << 18;
    end = ii < coarse - 1 ? std::min(static_cast<int>(ep.coarseFine[ii + 1]), fine) : fine;
    for (jj = static_cast<int>(ep.coarseFine[ii]); jj < end; jj++)
    {
      pts = coarsePts + (ep.finePts[jj] << 8);
      if (pts > timestamp)
        break;
    }
  }

  if (before)
    jj--;
  if (jj == end)
  {
    ii++;
    if (ii >= coarse)
      return packets;
    jj = static_cast<int>(ep.coarseFine[ii]);
  }
  if (jj < 0)
    jj = 0;
  if (jj >= fine)
    return packets;
  return (ep.coarsePacket[ii] & ~0x1FFFFu) + ep.finePacket[jj];
}

//! A PSI section, with the payload of each packet it takes, the first from where it starts,
//! and those packets among the ones it was found in
struct Section
{
  std::vector<uint8_t> data;
  std::vector<std::vector<uint8_t>> payloads;
  std::vector<int64_t> packets;
};

//! The first whole section of a table among the packets
bool FindSection(
    const uint8_t* packets, int64_t count, uint16_t pid, uint8_t table, Section& section)
{
  section = {};
  for (int64_t i = 0; i < count; ++i)
  {
    const uint8_t* packet = packets + i * PACKET;
    if (Pid(packet) != pid)
      continue;

    if (section.payloads.empty())
    {
      const size_t start = SectionStart(packet);
      if (!start || packet[start] != table)
        continue;
      section.payloads.emplace_back(packet + start, packet + PACKET);
    }
    else
    {
      const size_t payload = Payload(packet);
      if (!payload || StartsUnit(packet))
        return false;
      section.payloads.emplace_back(packet + payload, packet + PACKET);
    }

    section.packets.push_back(i);
    const std::vector<uint8_t>& last = section.payloads.back();
    section.data.insert(section.data.end(), last.begin(), last.end());
    const size_t length = 3 + (Be16(&section.data[1]) & 0xFFF);
    if (section.data.size() >= length)
    {
      section.data.resize(length);
      return length >= 16;
    }
  }
  return false;
}

//! The PMT PID of the first programme a PAT lists
uint16_t PmtPid(const Section& pat)
{
  for (size_t at = 8; at + 8 <= pat.data.size(); at += 4)
  {
    if (Be16(&pat.data[at]) != 0)
      return Be16(&pat.data[at + 2]) & 0x1FFF;
  }
  return 0;
}

//! Calls f(offset, length) for the entry of each elementary stream of a PMT section
template<typename F>
void ForEachStream(const std::vector<uint8_t>& pmt, F f)
{
  const size_t end = pmt.size() - 4;
  for (size_t at = 12 + (Be16(&pmt[10]) & 0xFFF); at + 5 <= end;)
  {
    const size_t length = 5 + (Be16(&pmt[at + 3]) & 0xFFF);
    if (at + length > end)
      break;
    f(at, length);
    at += length;
  }
}

/*!
 * \brief The payloads of the packets a PMT section takes, with an entry added after the others,
 *        and the section's length and CRC to match
 * \return empty when the packets have no room for the entry
 */
std::vector<std::vector<uint8_t>> AddToPmt(const Section& pmt, const std::vector<uint8_t>& entry)
{
  std::vector<uint8_t> patched(pmt.data.begin(), pmt.data.end() - 4);
  patched.insert(patched.end(), entry.begin(), entry.end());
  const size_t length = patched.size() + 4 - 3;
  if (length > 1021)
    return {};
  patched[1] = static_cast<uint8_t>((patched[1] & 0xF0) | (length >> 8));
  patched[2] = static_cast<uint8_t>(length & 0xFF);
  const uint32_t crc = Crc32(patched.data(), patched.size());
  for (int shift = 24; shift >= 0; shift -= 8)
    patched.push_back(static_cast<uint8_t>(crc >> shift));

  std::vector<std::vector<uint8_t>> pieces;
  size_t at = 0;
  for (const std::vector<uint8_t>& payload : pmt.payloads)
  {
    std::vector<uint8_t> piece(payload.size(), 0xFF);
    const size_t take = std::min(payload.size(), patched.size() - at);
    std::copy_n(patched.begin() + at, take, piece.begin());
    at += take;
    pieces.push_back(std::move(piece));
  }
  if (at < patched.size())
    return {};
  return pieces;
}

//! The extent of a view's clip a packet lies in
size_t ExtentOf(const std::vector<uint32_t>& extents, uint32_t packet)
{
  const auto next = std::upper_bound(extents.begin(), extents.end() - 1, packet);
  return static_cast<size_t>(std::max<std::ptrdiff_t>(next - extents.begin() - 1, 0));
}
} // namespace

CDSBlurayStereo::~CDSBlurayStereo()
{
  Close();
}

void CDSBlurayStereo::Close()
{
  for (Clip& clip : m_clips)
  {
    if (clip.file)
      clip.file->close(clip.file);
  }
  m_clips.clear();
  m_items.clear();
  m_pairs.clear();
  m_opening.clear();
  m_size = 0;
  m_window.clear();
  m_windowStart = 0;
}

bool CDSBlurayStereo::IsStereoPlaylist(BLURAY* bd, uint32_t playlist)
{
  const std::vector<uint8_t> mpls = ReadPlaylist(bd, playlist);
  return !mpls.empty() && Extension(mpls, Be32(&mpls[16]), 2, 1).first != nullptr;
}

bool CDSBlurayStereo::Open(BLURAY* bd, uint32_t playlist)
{
  Close();

  const std::vector<uint8_t> mpls = ReadPlaylist(bd, playlist);
  const std::vector<PlayItem> playItems = mpls.empty() ? std::vector<PlayItem>() : PlayItems(mpls);
  const std::vector<std::string> dependentClips =
      mpls.empty() ? std::vector<std::string>() : DependentClips(mpls);
  const bool angles = std::any_of(playItems.begin(), playItems.end(),
                                  [](const PlayItem& item) { return item.angles; });
  if (playItems.empty() || dependentClips.size() != playItems.size() || angles)
  {
    CLog::Log(LOGINFO,
              "{} - playlist {} has {} play item(s){} and {} clip(s) of the MVC view, which are "
              "not read this way",
              __FUNCTION__, playlist, playItems.size(), angles ? " with angles" : "",
              dependentClips.size());
    return false;
  }

  // Where each item starts in the playlist, 45 kHz
  int64_t start = 0;
  for (size_t i = 0; i < playItems.size(); ++i)
  {
    const PlayItem& playItem = playItems[i];
    const size_t clipIndex = OpenClip(bd, playItem.clip, dependentClips[i]);
    if (clipIndex == NO_CLIP)
    {
      Close();
      return false;
    }

    // As libbluray's _fill_clip cuts a clip: the first item, and one that continues seamlessly
    // from the item before it, from the clip's start
    const bool fromStart = i == 0 || playItem.connection == 5 || playItem.connection == 6;
    const auto cut =
        [&](const std::vector<uint8_t>& info, uint32_t packets, uint32_t& first, uint32_t& end)
    {
      const EntryPoints points = ReadEntryPoints(info);
      const uint32_t stcPacket = StcPacket(info, playItem.stc);
      first = fromStart ? 0 : LookupPacket(points, stcPacket, packets, playItem.in, true);
      end = std::min(LookupPacket(points, stcPacket, packets, playItem.out, false), packets);
    };

    const Clip& clip = m_clips[clipIndex];
    Item item{};
    item.clip = clipIndex;
    item.stc = playItem.stc;
    item.in = playItem.in;
    item.out = playItem.out;
    cut(clip.baseInfo, clip.baseExtents.back(), item.baseFirst, item.baseEnd);
    cut(clip.dependentInfo, clip.dependentExtents.back(), item.dependentFirst, item.dependentEnd);
    item.mvcFrom = item.dependentFirst;
    item.mvcUntil = item.dependentEnd;
    // As LAV's Blu-ray demuxer: the item's start in the playlist less its IN time, from the first
    // item's IN time on, which the stream starts at
    item.offset = 2 * (int64_t{playItems[0].in} + start - playItem.in);
    start += int64_t{playItem.out} - playItem.in;

    if (item.baseFirst >= item.baseEnd || item.dependentFirst >= item.dependentEnd)
    {
      CLog::Log(LOGINFO, "{} - play item {} of playlist {} plays nothing of clip {}", __FUNCTION__,
                i, playlist, playItem.clip);
      Close();
      return false;
    }

    m_items.push_back(item);
    AddPairs(m_items.size() - 1);
  }

  if (m_pairs.empty() || !FindOpening())
  {
    Close();
    return false;
  }

  const Pair& last = m_pairs.back();
  m_size = PACKET * (last.start + last.dependentPackets + last.basePackets);

  CLog::Log(LOGINFO,
            "{} - playlist {}: {} play item(s) from {} SSIF file(s), {} extent pairs, MVC video "
            "on PID {:#x}",
            __FUNCTION__, playlist, m_items.size(), m_clips.size(), m_pairs.size(),
            m_clips.front().mvcPid);
  for (const Item& item : m_items)
  {
    CLog::Log(LOGDEBUG, "{} - clip {}: base packets {}-{}, dependent {}-{}, timestamps moved by {}",
              __FUNCTION__, m_clips[item.clip].base, item.baseFirst, item.baseEnd,
              item.dependentFirst, item.dependentEnd, item.offset);
  }
  return true;
}

size_t CDSBlurayStereo::OpenClip(BLURAY* bd, const std::string& base, const std::string& dependent)
{
  for (size_t i = 0; i < m_clips.size(); ++i)
  {
    if (m_clips[i].base == base && m_clips[i].dependent == dependent)
      return i;
  }

  Clip clip;
  clip.base = base;
  clip.dependent = dependent;
  clip.baseInfo = ReadDiscFile(bd, "BDMV\\CLIPINF\\" + base + ".clpi");
  clip.dependentInfo = ReadDiscFile(bd, "BDMV\\CLIPINF\\" + dependent + ".clpi");
  clip.baseExtents = Extents(clip.baseInfo);
  clip.dependentExtents = Extents(clip.dependentInfo);
  if (clip.baseExtents.size() < 2 || clip.baseExtents.size() != clip.dependentExtents.size() ||
      clip.baseExtents[0] != 0 || clip.dependentExtents[0] != 0 ||
      !std::is_sorted(clip.baseExtents.begin(), clip.baseExtents.end()) ||
      !std::is_sorted(clip.dependentExtents.begin(), clip.dependentExtents.end()))
  {
    CLog::Log(LOGINFO, "{} - clips {} and {} give no extents to interleave the views by",
              __FUNCTION__, base, dependent);
    return NO_CLIP;
  }

  const std::string ssif = "BDMV\\STREAM\\SSIF\\" + base + ".ssif";
  clip.file = bd_open_file_dec(bd, ssif.c_str());
  if (!clip.file)
  {
    CLog::Log(LOGINFO, "{} - could not open {}", __FUNCTION__, ssif);
    return NO_CLIP;
  }

  const int64_t size = clip.file->seek(clip.file, 0, SEEK_END);
  const int64_t expected =
      PACKET * (int64_t{clip.baseExtents.back()} + clip.dependentExtents.back());
  if (size != expected)
  {
    CLog::Log(LOGINFO, "{} - {} is {} bytes, its clips {}", __FUNCTION__, ssif, size, expected);
    clip.file->close(clip.file);
    return NO_CLIP;
  }

  m_clips.push_back(std::move(clip));
  if (!ReadTables(m_clips.back()))
  {
    m_clips.back().file->close(m_clips.back().file);
    m_clips.pop_back();
    return NO_CLIP;
  }
  return m_clips.size() - 1;
}

bool CDSBlurayStereo::ReadTables(Clip& clip)
{
  const size_t index = static_cast<size_t>(&clip - m_clips.data());

  // Each extent opens with its view's PAT and PMT
  std::vector<uint8_t> packets;
  const auto readOpening = [&](bool dependent) -> int64_t
  {
    const std::vector<uint32_t>& extents = dependent ? clip.dependentExtents : clip.baseExtents;
    const uint32_t count = std::min(LOOK_PACKETS, extents[1] - extents[0]);
    return ReadView(index, dependent, 0, count, packets) ? count : 0;
  };

  Section pat;
  Section pmt;
  std::vector<uint8_t> mvcEntry;
  int64_t count = readOpening(true);
  if (FindSection(packets.data(), count, 0, 0, pat) &&
      FindSection(packets.data(), count, PmtPid(pat), 2, pmt))
  {
    ForEachStream(pmt.data,
                  [&](size_t at, size_t length)
                  {
                    if (!mvcEntry.empty() || pmt.data[at] != STREAM_TYPE_MVC)
                      return;
                    clip.mvcPid = Be16(&pmt.data[at + 1]) & 0x1FFF;
                    mvcEntry.assign(pmt.data.begin() + at, pmt.data.begin() + at + length);
                  });
  }
  if (mvcEntry.empty())
  {
    CLog::Log(LOGINFO, "{} - the dependent view of clip {} lists no MVC video", __FUNCTION__,
              clip.base);
    return false;
  }

  count = readOpening(false);
  if (!FindSection(packets.data(), count, 0, 0, pat) || (clip.pmtPid = PmtPid(pat)) == 0 ||
      !FindSection(packets.data(), count, clip.pmtPid, 2, pmt))
  {
    CLog::Log(LOGINFO, "{} - found no PMT of the base view of clip {}", __FUNCTION__, clip.base);
    return false;
  }

  bool listed = false;
  ForEachStream(pmt.data,
                [&](size_t at, size_t)
                {
                  const uint16_t pid = Be16(&pmt.data[at + 1]) & 0x1FFF;
                  if (pid == clip.mvcPid)
                    listed = true;
                  else if (IsCut(pid))
                    clip.streams.push_back(pid);
                });
  if (!listed)
  {
    clip.pmtPatched = AddToPmt(pmt, mvcEntry);
    if (clip.pmtPatched.empty())
    {
      CLog::Log(LOGINFO, "{} - the PMT of clip {} has no room for the MVC video", __FUNCTION__,
                clip.base);
      return false;
    }
    clip.pmtAsRead = pmt.payloads;
  }

  const auto transportPacket = [&packets](int64_t at)
  {
    const uint8_t* packet = &packets[static_cast<size_t>(at * PACKET)];
    return std::vector<uint8_t>(packet + 4, packet + PACKET);
  };
  clip.tables.push_back(transportPacket(pat.packets[0]));
  for (size_t part = 0; part < pmt.packets.size(); ++part)
  {
    std::vector<uint8_t> packet = transportPacket(pmt.packets[part]);
    if (!clip.pmtPatched.empty())
    {
      const std::vector<uint8_t>& patched = clip.pmtPatched[part];
      std::copy(patched.begin(), patched.end(), packet.end() - patched.size());
    }
    clip.tables.push_back(std::move(packet));
  }
  return true;
}

void CDSBlurayStereo::AddPairs(size_t index)
{
  const Item& item = m_items[index];
  const Clip& clip = m_clips[item.clip];
  int64_t start = 0;
  if (!m_pairs.empty())
    start = m_pairs.back().start + m_pairs.back().dependentPackets + m_pairs.back().basePackets;

  for (size_t extent = 0; extent + 1 < clip.baseExtents.size(); ++extent)
  {
    const uint32_t dependentFirst = std::max(clip.dependentExtents[extent], item.dependentFirst);
    const uint32_t dependentEnd = std::min(clip.dependentExtents[extent + 1], item.dependentEnd);
    const uint32_t baseFirst = std::max(clip.baseExtents[extent], item.baseFirst);
    const uint32_t baseEnd = std::min(clip.baseExtents[extent + 1], item.baseEnd);
    const uint32_t dependentPackets =
        dependentEnd > dependentFirst ? dependentEnd - dependentFirst : 0;
    const uint32_t basePackets = baseEnd > baseFirst ? baseEnd - baseFirst : 0;
    if (!dependentPackets && !basePackets)
      continue;

    m_pairs.push_back(
        {index, extent, dependentFirst, dependentPackets, baseFirst, basePackets, start, -1});
    start += int64_t{dependentPackets} + basePackets;
  }
}

bool CDSBlurayStereo::FindOpening()
{
  const Pair& first = m_pairs.front();
  const size_t clipIndex = m_items[first.item].clip;
  const Clip& clip = m_clips[clipIndex];
  std::vector<uint8_t> packets;
  const uint32_t count = std::min(LOOK_PACKETS, first.dependentPackets);
  if (!ReadView(clipIndex, true, first.dependentFirst, count, packets))
    return false;

  for (uint32_t i = 0; i < count && m_opening.size() < clip.tables.size(); ++i)
  {
    if (Pid(&packets[size_t{i} * PACKET]) != clip.mvcPid)
      m_opening.emplace_back(first.dependentFirst + i, clip.tables[m_opening.size()]);
  }
  if (m_opening.size() < clip.tables.size())
  {
    CLog::Log(LOGINFO, "{} - no room for the base view's PAT and PMT at the start", __FUNCTION__);
    return false;
  }
  return true;
}

bool CDSBlurayStereo::ScanEdges(Item& item)
{
  const Clip& clip = m_clips[item.clip];
  const int64_t in = int64_t{item.in} * 2;
  const int64_t out = int64_t{item.out} * 2;
  const uint32_t lookback = item.out > END_LOOKBACK ? item.out - END_LOOKBACK : 0;
  std::vector<uint8_t> packets;

  // As libbluray's m2ts_filter: a stream plays from its first PES that starts within the IN and
  // OUT times, looked for from IN's entry point on, as the units before it start before IN...
  item.gates.clear();
  for (uint16_t pid : clip.streams)
    item.gates.push_back({pid, item.baseEnd, item.baseEnd});

  const EntryPoints basePoints = ReadEntryPoints(clip.baseInfo);
  const uint32_t baseStc = StcPacket(clip.baseInfo, item.stc);
  const uint32_t startFirst = std::max(
      item.baseFirst, LookupPacket(basePoints, baseStc, clip.baseExtents.back(), item.in, true));
  const uint32_t startCount =
      startFirst < item.baseEnd ? std::min(START_PACKETS, item.baseEnd - startFirst) : 0;
  if (startCount && !ReadView(item.clip, false, startFirst, startCount, packets))
    return false;

  for (uint32_t i = 0; i < startCount; ++i)
  {
    const uint8_t* packet = &packets[size_t{i} * PACKET];
    const auto gate = std::find_if(item.gates.begin(), item.gates.end(),
                                   [pid = Pid(packet)](const Gate& g) { return g.pid == pid; });
    if (gate == item.gates.end() || gate->from != item.baseEnd || !StartsUnit(packet))
      continue;

    const int64_t pts = PesPts(packet);
    if (pts >= in && pts <= out)
      gate->from = startFirst + i;
  }
  // A stream that has not started by then plays on from there
  for (Gate& gate : item.gates)
    gate.from = std::min(gate.from, startFirst + startCount);

  // ...until its first PES that starts after OUT, or at OUT for subtitles and menus
  uint32_t endFirst = std::max(
      item.baseFirst, LookupPacket(basePoints, baseStc, clip.baseExtents.back(), lookback, true));
  endFirst = std::max(endFirst, item.baseEnd > END_PACKETS ? item.baseEnd - END_PACKETS : 0);
  if (endFirst < item.baseEnd)
  {
    if (!ReadView(item.clip, false, endFirst, item.baseEnd - endFirst, packets))
      return false;

    std::vector<bool> stopped(item.gates.size(), false);
    for (uint32_t i = 0; i < item.baseEnd - endFirst; ++i)
    {
      const uint8_t* packet = &packets[size_t{i} * PACKET];
      const uint16_t pid = Pid(packet);
      const auto gate = std::find_if(item.gates.begin(), item.gates.end(),
                                     [pid](const Gate& g) { return g.pid == pid; });
      if (gate == item.gates.end() || stopped[gate - item.gates.begin()] || !StartsUnit(packet))
        continue;

      const int64_t pts = PesPts(packet);
      if (pts > out || (pts == out && IsSubtitleOrMenu(pid)))
      {
        gate->until = endFirst + i;
        stopped[gate - item.gates.begin()] = true;
      }
    }
  }

  // The MVC view plays from its entry point at IN, as LAV would drop the pictures before it, and
  // stops where the base view's video does: LAV holds on to an MVC picture that has no base
  // picture, and it would stand in front of the next item's pictures
  const EntryPoints dependentPoints = ReadEntryPoints(clip.dependentInfo);
  const uint32_t dependentStc = StcPacket(clip.dependentInfo, item.stc);
  item.mvcFrom =
      std::max(item.dependentFirst, LookupPacket(dependentPoints, dependentStc,
                                                 clip.dependentExtents.back(), item.in, true));
  uint32_t mvcFirst =
      std::max(item.dependentFirst, LookupPacket(dependentPoints, dependentStc,
                                                 clip.dependentExtents.back(), lookback, true));
  mvcFirst =
      std::max(mvcFirst, item.dependentEnd > END_PACKETS ? item.dependentEnd - END_PACKETS : 0);
  item.mvcUntil = item.dependentEnd;
  if (mvcFirst < item.dependentEnd)
  {
    if (!ReadView(item.clip, true, mvcFirst, item.dependentEnd - mvcFirst, packets))
      return false;

    for (uint32_t i = 0; i < item.dependentEnd - mvcFirst; ++i)
    {
      const uint8_t* packet = &packets[size_t{i} * PACKET];
      if (Pid(packet) == clip.mvcPid && PesPts(packet) > out)
      {
        item.mvcUntil = mvcFirst + i;
        break;
      }
    }
  }

  item.gated = true;
  return true;
}

int64_t CDSBlurayStereo::Head(size_t index)
{
  Pair& pair = m_pairs[index];
  if (pair.head >= 0)
    return pair.head;

  // Up to and including the first packet that starts an MVC picture, which finishes the picture
  // the extent before ended with, or on some discs runs on into this one with
  const size_t clipIndex = m_items[pair.item].clip;
  const uint16_t mvcPid = m_clips[clipIndex].mvcPid;
  int64_t head = pair.dependentPackets;
  std::vector<uint8_t> packets;
  for (uint32_t at = 0; at < pair.dependentPackets && head == pair.dependentPackets;
       at += LOOK_PACKETS)
  {
    const uint32_t count = std::min(LOOK_PACKETS, pair.dependentPackets - at);
    if (!ReadView(clipIndex, true, pair.dependentFirst + at, count, packets))
      return -1;

    for (uint32_t i = 0; i < count; ++i)
    {
      const uint8_t* packet = &packets[size_t{i} * PACKET];
      if (Pid(packet) == mvcPid && StartsUnit(packet))
      {
        head = at + i + 1;
        break;
      }
    }
  }

  pair.head = head;
  return head;
}

bool CDSBlurayStereo::Locate(int64_t packet, Piece& piece)
{
  const auto baseStart = [this](size_t p)
  { return m_pairs[p].start + m_pairs[p].dependentPackets; };
  if (packet < baseStart(0))
  {
    piece = {0, true, m_pairs[0].dependentFirst + static_cast<uint32_t>(packet - m_pairs[0].start),
             baseStart(0)};
    return true;
  }

  // The last pair whose base part, heads not counted, starts at or before the packet
  size_t low = 0;
  size_t high = m_pairs.size();
  while (high - low > 1)
  {
    const size_t middle = (low + high) / 2;
    if (baseStart(middle) <= packet)
      low = middle;
    else
      high = middle;
  }

  // The base part comes after the head of the next pair's dependent part, and the rest of that
  // comes after the base part
  int64_t head = 0;
  if (low + 1 < m_pairs.size())
  {
    head = Head(low + 1);
    if (head < 0)
      return false;
  }

  const Pair& pair = m_pairs[low];
  const int64_t base = baseStart(low);
  const int64_t baseEnd = base + head + pair.basePackets;
  if (packet < base + head)
  {
    const Pair& next = m_pairs[low + 1];
    piece = {low + 1, true, next.dependentFirst + static_cast<uint32_t>(packet - base),
             base + head};
  }
  else if (packet < baseEnd)
  {
    piece = {low, false, pair.baseFirst + static_cast<uint32_t>(packet - base - head), baseEnd};
  }
  else
  {
    const Pair& next = m_pairs[low + 1];
    piece = {low + 1, true, next.dependentFirst + static_cast<uint32_t>(packet - next.start),
             baseStart(low + 1)};
  }
  return true;
}

int64_t CDSBlurayStereo::Offset(const Clip& clip, bool dependent, uint32_t packet) const
{
  // The SSIF holds extent k of the dependent view, then extent k of the base view, k from 0 on
  if (dependent)
  {
    const size_t extent = ExtentOf(clip.dependentExtents, packet);
    return PACKET * (int64_t{packet} + clip.baseExtents[extent]);
  }
  const size_t extent = ExtentOf(clip.baseExtents, packet);
  return PACKET * (int64_t{clip.dependentExtents[extent + 1]} + packet);
}

bool CDSBlurayStereo::ReadView(
    size_t clipIndex, bool dependent, uint32_t first, uint32_t count, std::vector<uint8_t>& out)
{
  const Clip& clip = m_clips[clipIndex];
  const std::vector<uint32_t>& extents = dependent ? clip.dependentExtents : clip.baseExtents;
  out.resize(size_t{count} * PACKET);
  for (uint32_t done = 0; done < count;)
  {
    const uint32_t packet = first + done;
    const size_t extent = ExtentOf(extents, packet);
    const uint32_t run = std::min(count - done, extents[extent + 1] - packet);
    if (run == 0 || !ReadUnits(clipIndex, Offset(clip, dependent, packet),
                               &out[size_t{done} * PACKET], int64_t{run} * PACKET))
      return false;
    done += run;
  }
  return true;
}

bool CDSBlurayStereo::ReadUnits(size_t clipIndex, int64_t offset, uint8_t* buffer, int64_t size)
{
  Clip& clip = m_clips[clipIndex];

  // A decrypting handle reads whole aligned units from their start
  const int64_t fileSize =
      PACKET * (int64_t{clip.baseExtents.back()} + clip.dependentExtents.back());
  const int64_t first = offset - offset % UNIT;
  const int64_t end = std::min(fileSize, (offset + size + UNIT - 1) / UNIT * UNIT);
  if (first != offset || end != offset + size)
  {
    if (end < offset + size)
      return false;

    std::vector<uint8_t> units(static_cast<size_t>(end - first));
    if (!ReadUnits(clipIndex, first, units.data(), end - first))
      return false;
    std::memcpy(buffer, units.data() + (offset - first), static_cast<size_t>(size));
    return true;
  }

  if (clip.filePosition != offset)
  {
    if (clip.file->seek(clip.file, offset, SEEK_SET) != offset)
    {
      clip.filePosition = -1;
      return false;
    }
    clip.filePosition = offset;
  }

  for (int64_t done = 0; done < size;)
  {
    const int64_t got = clip.file->read(clip.file, buffer + done, size - done);
    if (got <= 0)
    {
      clip.filePosition = -1;
      return false;
    }
    done += got;
    clip.filePosition += got;
  }
  return true;
}

bool CDSBlurayStereo::ReadFile(size_t clipIndex, int64_t offset, uint8_t* buffer, int64_t size)
{
  const Clip& clip = m_clips[clipIndex];
  const int64_t fileSize =
      PACKET * (int64_t{clip.baseExtents.back()} + clip.dependentExtents.back());
  while (size > 0)
  {
    const int64_t windowEnd = m_windowStart + static_cast<int64_t>(m_window.size());
    if (clipIndex != m_windowClip || offset < m_windowStart || offset >= windowEnd)
    {
      const int64_t first = offset - offset % UNIT;
      const int64_t wanted = (offset + size - first + UNIT - 1) / UNIT * UNIT;
      const int64_t end = std::min(fileSize, first + std::max(READ_AHEAD, wanted));
      if (end <= offset)
        return false;

      m_window.resize(static_cast<size_t>(end - first));
      if (!ReadUnits(clipIndex, first, m_window.data(), end - first))
      {
        m_window.clear();
        return false;
      }
      m_windowClip = clipIndex;
      m_windowStart = first;
      continue;
    }

    const int64_t take = std::min(size, windowEnd - offset);
    std::memcpy(buffer, m_window.data() + (offset - m_windowStart), static_cast<size_t>(take));
    buffer += take;
    offset += take;
    size -= take;
  }
  return true;
}

void CDSBlurayStereo::Rework(uint8_t* packets, int64_t count, const Piece& piece) const
{
  static constexpr uint8_t NULL_PACKET_HEADER[] = {0x47, 0x1F, 0xFF, 0x10};
  const auto wipe = [](uint8_t* packet)
  {
    std::memcpy(packet + 4, NULL_PACKET_HEADER, sizeof(NULL_PACKET_HEADER));
    std::memset(packet + 8, 0xFF, PACKET - 8);
  };

  const Item& item = m_items[m_pairs[piece.pair].item];
  const Clip& clip = m_clips[item.clip];
  const bool openingClip = item.clip == m_items.front().clip;

  for (int64_t i = 0; i < count; ++i)
  {
    uint8_t* packet = packets + i * PACKET;
    const uint32_t number = piece.packet + static_cast<uint32_t>(i);
    const uint16_t pid = Pid(packet);
    if (piece.dependent)
    {
      // Kept the same length, so that the stream's positions stay the same
      if (pid != clip.mvcPid)
      {
        const auto opening =
            openingClip ? std::find_if(m_opening.begin(), m_opening.end(),
                                       [number](const auto& o) { return o.first == number; })
                        : m_opening.end();
        if (opening != m_opening.end())
          std::copy(opening->second.begin(), opening->second.end(), packet + 4);
        else
          wipe(packet);
        continue;
      }
      if (number < item.mvcFrom || number >= item.mvcUntil)
      {
        wipe(packet);
        continue;
      }
    }
    else if (pid == clip.pmtPid)
    {
      // Only the PMT the disc carries throughout is replaced. Told apart by its bytes, because a
      // packet carrying the rest of the section does not say which part it is.
      const bool first = StartsUnit(packet);
      const size_t start = first ? SectionStart(packet) : Payload(packet);
      for (size_t part = first ? 0 : 1; start && part < clip.pmtAsRead.size(); ++part)
      {
        const std::vector<uint8_t>& asRead = clip.pmtAsRead[part];
        if (start + asRead.size() == PACKET &&
            std::memcmp(packet + start, asRead.data(), asRead.size()) == 0)
        {
          std::memcpy(packet + start, clip.pmtPatched[part].data(), asRead.size());
          break;
        }
        if (first)
          break;
      }
      continue;
    }
    else
    {
      const auto gate = std::find_if(item.gates.begin(), item.gates.end(),
                                     [pid](const Gate& g) { return g.pid == pid; });
      if (gate != item.gates.end() && (number < gate->from || number >= gate->until))
      {
        wipe(packet);
        continue;
      }
    }

    if (item.offset)
      MoveTimestamps(packet, item.offset);
  }
}

int64_t CDSBlurayStereo::Read(int64_t position, uint8_t* buffer, int64_t size)
{
  int64_t done = 0;
  while (done < size && position < m_size)
  {
    Piece piece;
    if (!Locate(position / PACKET, piece))
      return done > 0 ? done : -1;

    Item& item = m_items[m_pairs[piece.pair].item];
    if (!item.gated && !ScanEdges(item))
      return done > 0 ? done : -1;

    // Whole packets, so that each can be looked at
    const int64_t into = position % PACKET;
    const int64_t take = std::min({size - done, piece.end * PACKET - position, READ_AHEAD});
    const int64_t packets = (into + take + PACKET - 1) / PACKET;
    m_packets.resize(static_cast<size_t>(packets * PACKET));
    if (!ReadFile(item.clip, Offset(m_clips[item.clip], piece.dependent, piece.packet),
                  m_packets.data(), packets * PACKET))
      return done > 0 ? done : -1;

    Rework(m_packets.data(), packets, piece);
    std::memcpy(buffer + done, m_packets.data() + into, static_cast<size_t>(take));
    done += take;
    position += take;
  }
  return done;
}

#endif
