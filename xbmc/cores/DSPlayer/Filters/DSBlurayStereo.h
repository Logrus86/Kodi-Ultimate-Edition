#pragma once

/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

struct bluray;
struct bd_file_s;

/*!
 * \brief Presents both views of a Blu-ray 3D playlist as one transport stream
 *
 * A 3D disc keeps a clip's base view and MVC view in its SSIF file, interleaved in extents, each
 * extent of the dependent view ahead of the base view's extent of the same stretch. Read from
 * here, the splitter gets the MVC view in the same transport stream as the base view, and LAV
 * combines the two as it does for any 3D transport stream. So the clips need no Windows path,
 * and a disc image plays without being mounted. What is changed on the way:
 * - The dependent view's extents carry a PAT, PMT and PCR of their own on the base view's PIDs,
 *   which the demuxer takes for changes of programme. There everything but the MVC video becomes
 *   a null packet, and the base view's PMT lists the MVC video as well. LAV pairs the two views
 *   only when it knows the programme before the first MVC packet, so the packets that open the
 *   stream carry the base view's PAT and PMT instead.
 * - The demuxer finishes a picture only when the next one starts, so the last MVC picture of an
 *   extent would reach LAV after its base picture, and LAV drops a base picture it has no MVC
 *   picture for. Each base extent is therefore read after the start of the next dependent
 *   extent, up to and including the first packet that starts a picture.
 * - A playlist of several play items, such as one that branches seamlessly, is read item after
 *   item. Each takes the part of its clip libbluray would read for it, with the packets before
 *   its IN time and after its OUT time made null packets, as libbluray's m2ts_filter does. Every
 *   timestamp of an item is moved by the item's start in the playlist less its IN time, as
 *   LAV's Blu-ray demuxer moves them, so that the stream's time runs on from item to item.
 */
class CDSBlurayStereo
{
public:
  CDSBlurayStereo() = default;
  ~CDSBlurayStereo();
  CDSBlurayStereo(const CDSBlurayStereo&) = delete;
  CDSBlurayStereo& operator=(const CDSBlurayStereo&) = delete;

  //! Whether a playlist of the disc presents 3D: its extension data carries STN_table_SS
  static bool IsStereoPlaylist(struct bluray* bd, uint32_t playlist);

  /*!
   * \brief Get ready to read a playlist of the disc
   * \return false when a play item has angles, or the playlist's clips cannot be read this way
   */
  bool Open(struct bluray* bd, uint32_t playlist);

  //! Length of the stream
  int64_t Size() const { return m_size; }

  //! Reads the stream at a position: the bytes read, 0 at its end, -1 on an error
  int64_t Read(int64_t position, uint8_t* buffer, int64_t size);

private:
  //! The SSIF of a base view's clip, with the dependent view's clip it interleaves
  struct Clip
  {
    std::string base;
    std::string dependent;
    struct bd_file_s* file{nullptr};
    int64_t filePosition{-1};
    //! The packet each extent starts at in the base and in the dependent view's clip, then the
    //! clip's packet count
    std::vector<uint32_t> baseExtents;
    std::vector<uint32_t> dependentExtents;
    std::vector<uint8_t> baseInfo;
    std::vector<uint8_t> dependentInfo;
    uint16_t mvcPid{0};
    uint16_t pmtPid{0};
    //! Elementary streams of the base view, as its PMT lists them
    std::vector<uint16_t> streams;
    //! Payload of each packet of the base view's PMT section, as on the disc and with the MVC
    //! video listed, the first one from where the section starts in its packet
    std::vector<std::vector<uint8_t>> pmtAsRead;
    std::vector<std::vector<uint8_t>> pmtPatched;
    //! The base view's PAT and PMT packets, the MVC video listed, to open the stream with
    std::vector<std::vector<uint8_t>> tables;
  };

  //! The packets of a clip one of the base view's streams plays in for an item
  struct Gate
  {
    uint16_t pid;
    uint32_t from;
    uint32_t until;
  };

  //! What a play item plays of its clip
  struct Item
  {
    size_t clip;
    //! Packets of each view's clip, as libbluray cuts the clip for the item
    uint32_t baseFirst;
    uint32_t baseEnd;
    uint32_t dependentFirst;
    uint32_t dependentEnd;
    uint8_t stc;
    uint32_t in; //!< 45 kHz
    uint32_t out;
    int64_t offset; //!< 90 kHz, added to the item's timestamps
    bool gated{false};
    std::vector<Gate> gates;
    //! The MVC packets the item plays
    uint32_t mvcFrom;
    uint32_t mvcUntil;
  };

  //! An extent of each view, cut to what an item plays of it
  struct Pair
  {
    size_t item;
    size_t extent;
    uint32_t dependentFirst;
    uint32_t dependentPackets;
    uint32_t baseFirst;
    uint32_t basePackets;
    //! Where the pair's dependent part starts in the stream, in packets, heads not counted
    int64_t start;
    //! See Head, -1 while not yet looked for
    int64_t head{-1};
  };

  //! A stretch of the stream that lies in one place of one view
  struct Piece
  {
    size_t pair;
    bool dependent;
    uint32_t packet; //!< in the view's clip, of the position asked about
    int64_t end; //!< where in the stream, in packets, the stretch ends
  };

  void Close();
  size_t OpenClip(struct bluray* bd, const std::string& base, const std::string& dependent);
  bool ReadTables(Clip& clip);
  void AddPairs(size_t item);
  bool FindOpening();
  //! Finds where the item's streams start and stop playing, the first time the item is read
  bool ScanEdges(Item& item);
  bool Locate(int64_t packet, Piece& piece);
  //! Packets of a pair's dependent part that are read ahead of the base part before it, -1 when
  //! they cannot be read
  int64_t Head(size_t pair);
  //! Where a packet of a view's clip lies in the clip's SSIF
  int64_t Offset(const Clip& clip, bool dependent, uint32_t packet) const;
  //! Reads packets of one view of a clip in their order, across its extents
  bool ReadView(
      size_t clip, bool dependent, uint32_t first, uint32_t count, std::vector<uint8_t>& out);
  //! Reads the file straight, at whole aligned units
  bool ReadUnits(size_t clip, int64_t offset, uint8_t* buffer, int64_t size);
  //! Reads the file through a window that is read ahead
  bool ReadFile(size_t clip, int64_t offset, uint8_t* buffer, int64_t size);
  void Rework(uint8_t* packets, int64_t count, const Piece& piece) const;

  std::vector<Clip> m_clips;
  std::vector<Item> m_items;
  std::vector<Pair> m_pairs;
  int64_t m_size{0};
  //! The packets of the first item's dependent view that open the stream with the base view's PAT
  //! and PMT, and the transport packets they become
  std::vector<std::pair<uint32_t, std::vector<uint8_t>>> m_opening;
  std::vector<uint8_t> m_packets;
  std::vector<uint8_t> m_window;
  size_t m_windowClip{0};
  int64_t m_windowStart{0};
};
