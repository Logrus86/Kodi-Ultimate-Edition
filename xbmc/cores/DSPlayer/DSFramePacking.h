#pragma once

/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "utils/Geometry.h"
#include "windowing/Resolution.h"

#include <string>

class CFileItem;
struct IBaseFilter;

/*!
 * \brief Plays a Blu-ray 3D disc as HDMI 1.4a frame packing
 *
 * MPC-BE's video decoder packs the two views of an MVC stream one above the other with a gap
 * between them, 1920x2205 for 1080p and 1280x1470 for 720p, and a display mode of exactly that
 * size carries the picture to a 3D display as it is. The modes are not created here: a 3D disc
 * on a display without one plays as it always did.
 */
class CDSFramePacking
{
public:
  //! File item property that sends a disc down the frame packing graph, see mediasconfig.xml
  static constexpr const char* PROPERTY = "dsplayer.stereo3d";
  static constexpr const char* VALUE = "framepacking";

  /*!
   * \brief Sends a 3D disc down the frame packing graph with its 3D playlist
   *
   * A disc folder is pointed at the playlist, where LAV's Blu-ray demuxer finds both views. A
   * disc image stays as it is, and the Blu-ray source reads the playlist out of it, see
   * StereoPlaylist.
   * \return false when the item is not a 3D disc or the display has no frame packing mode
   */
  static bool Prepare(CFileItem& item);

  //! Whether Prepare would take the item, asked before playback starts
  static bool WillFramePack(const CFileItem& item);

  //! The 3D playlist Prepare chose for a disc image, which the Blu-ray source reads both views
  //! of, see CDSBlurayStereo; -1 for any other path
  static int StereoPlaylist(const std::string& kodiPath);

  //! Tells the decoder of the frame packing graph to pack its views
  static void SetDecoder(IBaseFilter* decoder);

  //! Starts frame packing when the graph hands the renderer a frame packed picture
  static void NoteGraphBuilt();

  static bool Active();

  //! The frame packing mode for the film, RES_INVALID when the display has none
  static RESOLUTION DisplayMode(float fps, int videoWidth);

  /*!
   * \brief Draws the GUI once for each eye once Kodi has taken on the frame packing mode
   *
   * Not before: switching the stereo mode applies the GUI resolution again, which would take
   * the display back out of a mode Kodi does not know it is in yet. Safe from any thread.
   */
  static void NoteGuiResolution(RESOLUTION res);

  /*!
   * \brief The screen a frame packed picture fills, with the video window grown to cover it
   *
   * The GUI lays itself out for one view, so the rectangles it works out are a view's.
   * \return false when frame packing is not active, leaving the rectangle as it is
   */
  static bool FillScreen(CRect& screen);

  //! Swaps which view goes to which eye
  static bool SwapEyes();

  //! Lets go of the decoder before the graph is taken apart
  static void ReleaseDecoder();

  //! Undoes everything Prepare and NoteGraphBuilt did, once the graph is gone. The GUI stays
  //! drawn for each eye when the film played next is frame packed too.
  static void Finish(bool keepGuiSplit = false);

  //! Height of one view in a frame packed picture, the gap between the views being 1/24 of it
  static int EyeHeight(int frameHeight) { return frameHeight * 24 / 49; }

  //! Where the second view of a frame packed picture starts
  static int SecondEyeTop(int frameHeight) { return frameHeight * 25 / 49; }

  static bool IsFramePackedSize(int width, int height)
  {
    return (width == 1920 && height == 2205) || (width == 1280 && height == 1470);
  }
};
