/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "DSFramePacking.h"

#include "DSPlayer.h"
#include "DSUtil/DSUtil.h"
#include "FileItem.h"
#include "GraphFilters.h"
#include "ServiceBroker.h"
#include "Utils/DSFileUtils.h"
#include "filesystem/File.h"
#include "messaging/ApplicationMessenger.h"
#include "platform/win32/CharsetConverter.h"
#include "settings/DisplaySettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "threads/CriticalSection.h"
#include "utils/StringUtils.h"
#include "utils/URIUtils.h"
#include "utils/log.h"
#include "windowing/GraphicContext.h"
#include "windowing/WinSystem.h"

#if defined(HAVE_LIBBLURAY)
#include <libbluray/bluray.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include <VirtDisk.h>
#include <winioctl.h>

using namespace std::chrono_literals;

namespace
{
// MPC-BE's IExFilterConfig, through which its video decoder takes the MVC output mode
interface __declspec(uuid("37CBDF10-D65E-4E5A-8F37-40E0C8EA1695")) IMpcExFilterConfig
  : public IUnknown
{
  STDMETHOD(Flt_GetBool)(LPCSTR field, bool* value) PURE;
  STDMETHOD(Flt_GetInt)(LPCSTR field, int* value) PURE;
  STDMETHOD(Flt_GetInt64)(LPCSTR field, __int64* value) PURE;
  STDMETHOD(Flt_GetDouble)(LPCSTR field, double* value) PURE;
  STDMETHOD(Flt_GetString)(LPCSTR field, LPWSTR* value, unsigned* chars) PURE;
  STDMETHOD(Flt_GetBin)(LPCSTR field, LPVOID* value, unsigned* size) PURE;

  STDMETHOD(Flt_SetBool)(LPCSTR field, bool value) PURE;
  STDMETHOD(Flt_SetInt)(LPCSTR field, int value) PURE;
  STDMETHOD(Flt_SetInt64)(LPCSTR field, __int64 value) PURE;
  STDMETHOD(Flt_SetDouble)(LPCSTR field, double value) PURE;
  STDMETHOD(Flt_SetString)(LPCSTR field, LPWSTR value, int chars) PURE;
  STDMETHOD(Flt_SetBin)(LPCSTR field, LPVOID value, int size) PURE;
};

// MPC-BE's IMPCVideoDecFilter as far as SetActiveCodecs, which is all that is called. Its
// enumerations are passed as int.
interface __declspec(uuid("CDC3B5B3-A8B0-4c70-A805-9FC80CDEF262")) IMpcVideoDecFilter
  : public IUnknown
{
  STDMETHOD(SetThreadNumber(int nValue)) PURE;
  STDMETHOD_(int, GetThreadNumber()) PURE;
  STDMETHOD(SetDiscardMode(int nValue)) PURE;
  STDMETHOD_(int, GetDiscardMode()) PURE;
  STDMETHOD(SetScanType(int nValue)) PURE;
  STDMETHOD_(int, GetScanType()) PURE;
  STDMETHOD(SetARMode(int nValue)) PURE;
  STDMETHOD_(int, GetARMode()) PURE;

  STDMETHOD(SetHwCodec(int hwcodec, bool enable)) PURE;
  STDMETHOD_(bool, GetHwCodec(int hwcodec)) PURE;
  STDMETHOD(SetHwDecoder(int value)) PURE;
  STDMETHOD_(int, GetHwDecoder()) PURE;
  STDMETHOD(SetDXVACheckCompatibility(int nValue)) PURE;
  STDMETHOD_(int, GetDXVACheckCompatibility()) PURE;
  STDMETHOD(SetDXVA_SD(int nValue)) PURE;
  STDMETHOD_(int, GetDXVA_SD()) PURE;

  STDMETHOD(SetSwRefresh(int nValue)) PURE;
  STDMETHOD(SetSwPixelFormat(int pf, bool enable)) PURE;
  STDMETHOD_(bool, GetSwPixelFormat(int pf)) PURE;
  STDMETHOD(SetSwConvertToRGB(bool enable)) PURE;
  STDMETHOD_(bool, GetSwConvertToRGB()) PURE;
  STDMETHOD(SetSwRGBLevels(int nValue)) PURE;
  STDMETHOD_(int, GetSwRGBLevels()) PURE;

  STDMETHOD(SetActiveCodecs(ULONGLONG nValue)) PURE;
  STDMETHOD_(ULONGLONG, GetActiveCodecs()) PURE;
};

// CODEC_H264_MVC in IMPCVideoDec.h. The standalone decoder leaves it off unless its settings
// in the registry turn it on.
constexpr ULONGLONG CODEC_H264_MVC = 1ULL << 33;

// MVC_OUTPUT_FramePacking in MPC-BE's MSDKDecoder.h
constexpr int MVC_OUTPUT_FRAMEPACKING = 4;

// VIRTUAL_STORAGE_TYPE_VENDOR_MICROSOFT, which VirtDisk.h only declares
constexpr GUID VENDOR_MICROSOFT = {
    0xec984aec, 0xa0f9, 0x47e9, {0x90, 0x1f, 0x71, 0x41, 0x5a, 0x66, 0x34, 0x5b}};

CCriticalSection g_lock;
Com::SComPtr<IMpcExFilterConfig> g_decoder;
bool g_swapEyes = false;
bool g_guiSplit = false;
std::atomic<bool> g_active{false};
//! The disc image mounted for the 3D graph, detached when the handle is closed
HANDLE g_image = INVALID_HANDLE_VALUE;

int MvcMode()
{
  return (MVC_OUTPUT_FRAMEPACKING << 16) | (g_swapEyes ? 1 : 0);
}

/*!
 * \brief For the skin: the 3D button of the OSD and its eye swap toggle
 *
 * Posted to the application thread rather than set in place. The window manager needs the
 * graphics context, which the application thread holds while it waits for the player thread to
 * open a file.
 */
void SetHomeProperties(bool active, bool swapped)
{
  const auto post = [](const char* key, bool on)
  {
    CServiceBroker::GetAppMessenger()->PostMsg(
        TMSG_EXECUTE_BUILT_IN, -1, -1, nullptr,
        on ? StringUtils::Format("SetProperty({},true,home)", key)
           : StringUtils::Format("ClearProperty({},home)", key));
  };
  post("DSPlayer.FramePacking", active);
  post("DSPlayer.FramePacking.SwapEyes", active && swapped);
}

void LeaveGuiSplit()
{
  if (!g_guiSplit)
    return;

  CServiceBroker::GetWinSystem()->GetGfxContext().SetStereoMode(RenderStereoMode::OFF);
  g_guiSplit = false;
}

/*!
 * \brief Mounts a disc image so its files get paths Windows can open
 *
 * LAV opens the MVC extension of a 3D playlist as an ordinary file next to the playlist, which
 * does not exist inside an image. Taken from MPC-BE's CDiskImage::MountWin8.
 * \return the root of the mounted volume, empty when the image could not be mounted
 */
std::string MountImage(const std::string& image)
{
  static HMODULE module = LoadLibraryW(L"VirtDisk.dll");
  if (!module)
    return {};

  const auto openVirtualDisk =
      reinterpret_cast<decltype(&OpenVirtualDisk)>(GetProcAddress(module, "OpenVirtualDisk"));
  const auto attachVirtualDisk =
      reinterpret_cast<decltype(&AttachVirtualDisk)>(GetProcAddress(module, "AttachVirtualDisk"));
  const auto getPhysicalPath = reinterpret_cast<decltype(&GetVirtualDiskPhysicalPath)>(
      GetProcAddress(module, "GetVirtualDiskPhysicalPath"));
  if (!openVirtualDisk || !attachVirtualDisk || !getPhysicalPath)
    return {};

  VIRTUAL_STORAGE_TYPE type{};
  type.DeviceId = VIRTUAL_STORAGE_TYPE_DEVICE_ISO;
  type.VendorId = VENDOR_MICROSOFT;

  OPEN_VIRTUAL_DISK_PARAMETERS open{};
  open.Version = OPEN_VIRTUAL_DISK_VERSION_1;

  const std::wstring path = KODI::PLATFORM::WINDOWS::ToW(image);
  HANDLE disk = INVALID_HANDLE_VALUE;
  DWORD result = openVirtualDisk(&type, path.c_str(), VIRTUAL_DISK_ACCESS_READ,
                                 OPEN_VIRTUAL_DISK_FLAG_NONE, &open, &disk);
  if (result != ERROR_SUCCESS)
  {
    CLog::Log(LOGERROR, "{} - could not open \"{}\" ({})", __FUNCTION__, image, result);
    return {};
  }

  ATTACH_VIRTUAL_DISK_PARAMETERS attach{};
  attach.Version = ATTACH_VIRTUAL_DISK_VERSION_1;
  result = attachVirtualDisk(disk, nullptr, ATTACH_VIRTUAL_DISK_FLAG_READ_ONLY, 0, &attach,
                             nullptr);

  wchar_t device[MAX_PATH] = {};
  ULONG deviceSize = sizeof(device);
  unsigned int number = 0;
  if (result != ERROR_SUCCESS || getPhysicalPath(disk, &deviceSize, device) != ERROR_SUCCESS ||
      swscanf_s(device, L"\\\\.\\CDROM%u", &number) != 1)
  {
    CLog::Log(LOGERROR, "{} - could not mount \"{}\" ({})", __FUNCTION__, image, result);
    CloseHandle(disk);
    return {};
  }

  // Windows gives the new volume its drive letter a moment after the image is attached
  std::string root;
  for (int attempt = 0; attempt < 50 && root.empty(); ++attempt)
  {
    if (attempt > 0)
      std::this_thread::sleep_for(100ms);

    wchar_t volume[MAX_PATH] = {};
    HANDLE find = FindFirstVolumeW(volume, MAX_PATH);
    if (find == INVALID_HANDLE_VALUE)
      continue;

    do
    {
      std::wstring name(volume);
      if (!name.empty() && name.back() == L'\\')
        name.pop_back();

      HANDLE handle = CreateFileW(name.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                  OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
      if (handle == INVALID_HANDLE_VALUE)
        continue;

      STORAGE_DEVICE_NUMBER deviceNumber{};
      DWORD bytes = 0;
      const bool match =
          DeviceIoControl(handle, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &deviceNumber,
                          sizeof(deviceNumber), &bytes, nullptr) &&
          deviceNumber.DeviceType == FILE_DEVICE_CD_ROM && deviceNumber.DeviceNumber == number;
      CloseHandle(handle);
      if (!match)
        continue;

      wchar_t paths[MAX_PATH] = {};
      DWORD length = MAX_PATH;
      if (GetVolumePathNamesForVolumeNameW(volume, paths, length, &length) && paths[0])
        root = KODI::PLATFORM::WINDOWS::FromW(paths);
      break;
    } while (FindNextVolumeW(find, volume, MAX_PATH));
    FindVolumeClose(find);
  }

  if (root.empty())
  {
    CLog::Log(LOGERROR, "{} - \"{}\" was attached but got no drive letter", __FUNCTION__, image);
    CloseHandle(disk);
    return {};
  }

  g_image = disk;
  CLog::Log(LOGINFO, "{} - \"{}\" mounted at {}", __FUNCTION__, image, root);
  return root;
}

void UnmountImage()
{
  if (g_image == INVALID_HANDLE_VALUE)
    return;

  CloseHandle(g_image);
  g_image = INVALID_HANDLE_VALUE;
  CLog::Log(LOGINFO, "{} - disc image unmounted", __FUNCTION__);
}

//! A playlist presents 3D when its extension data carries STN_table_SS (ID1 2, ID2 1)
bool IsStereoPlaylist(const std::string& path)
{
  std::vector<uint8_t> data;
  XFILE::CFile file;
  if (file.LoadFile(path, data) <= 0 || data.size() < 20 || std::memcmp(data.data(), "MPLS", 4))
    return false;

  const auto be16 = [&data](size_t at) { return (data[at] << 8) | data[at + 1]; };
  const auto be32 = [&data](size_t at)
  {
    return static_cast<uint32_t>(data[at] << 24 | data[at + 1] << 16 | data[at + 2] << 8 |
                                 data[at + 3]);
  };

  // ExtensionData(): length, data block address, 3 reserved bytes, entry count, then entries of
  // ID1, ID2, start address and length
  const size_t extension = be32(0x10);
  if (extension == 0 || extension + 12 > data.size() || be32(extension) == 0)
    return false;

  const unsigned int entries = data[extension + 11];
  for (unsigned int i = 0; i < entries; ++i)
  {
    const size_t entry = extension + 12 + i * 12;
    if (entry + 12 > data.size())
      break;
    if (be16(entry) == 2 && be16(entry + 2) == 1)
      return true;
  }
  return false;
}

//! Whether the disc says it holds 3D. libbluray reads an image as it is, without mounting it.
bool HasStereoContent(const std::string& disc)
{
#if defined(HAVE_LIBBLURAY)
  BLURAY* bd = bd_open(disc.c_str(), nullptr);
  if (!bd)
  {
    CLog::Log(LOGERROR, "{} - libbluray could not open \"{}\"", __FUNCTION__, disc);
    return false;
  }

  const BLURAY_DISC_INFO* info = bd_get_disc_info(bd);
  const bool stereo = info && info->bluray_detected && info->content_exist_3D;
  bd_close(bd);

  if (!stereo)
    CLog::Log(LOGINFO, "{} - \"{}\" holds no 3D content", __FUNCTION__, disc);
  return stereo;
#else
  return false;
#endif
}

//! The longest playlist of the disc that presents 3D, or -1
int FindStereoPlaylist(const std::string& root)
{
#if defined(HAVE_LIBBLURAY)
  BLURAY* bd = bd_open(root.c_str(), nullptr);
  if (!bd)
  {
    CLog::Log(LOGERROR, "{} - libbluray could not open \"{}\"", __FUNCTION__, root);
    return -1;
  }

  int best = -1;
  uint64_t longest = 0;
  const uint32_t titles = bd_get_titles(bd, TITLES_RELEVANT, 0);
  for (uint32_t i = 0; i < titles; ++i)
  {
    BLURAY_TITLE_INFO* title = bd_get_title_info(bd, i, 0);
    if (!title)
      continue;

    const std::string playlist =
        StringUtils::Format("{}BDMV\\PLAYLIST\\{:05}.mpls", root, title->playlist);
    if (title->duration > longest && IsStereoPlaylist(playlist))
    {
      best = static_cast<int>(title->playlist);
      longest = title->duration;
    }
    bd_free_title_info(title);
  }

  bd_close(bd);
  if (best < 0)
    CLog::Log(LOGWARNING, "{} - \"{}\" has no 3D playlist", __FUNCTION__, root);
  return best;
#else
  return -1;
#endif
}

bool DecoderAvailable()
{
  return XFILE::CFile::Exists("special://profile/dsplayer/MPCVideoDec/MPCVideoDec.ax") ||
         XFILE::CFile::Exists("special://xbmc/system/players/dsplayer/MPCVideoDec/MPCVideoDec.ax");
}

//! The root of a disc that plays frame packed, as Windows sees it; empty for any other path
std::string FramePackedDisc(const std::string& kodiPath)
{
  if (CDSFile::DiscTypeOf(kodiPath) != CDSFile::DiscType::Bluray)
    return {};

  if (CDSFramePacking::DisplayMode(24000.0f / 1001.0f, 1920) == RES_INVALID)
  {
    CLog::Log(LOGINFO, "{} - the display has no frame packing mode, a 3D disc plays as 2D",
              __FUNCTION__);
    return {};
  }

  if (!DecoderAvailable())
  {
    CLog::Log(LOGWARNING, "{} - MPCVideoDec.ax is missing, a 3D disc plays as 2D", __FUNCTION__);
    return {};
  }

  std::string path = CDSFile::SmbToUncPath(kodiPath);
  StringUtils::Replace(path, "/", "\\");
  path = CDSFile::BlurayDiscRoot(path);
  return HasStereoContent(path) ? path : std::string();
}
} // namespace

bool CDSFramePacking::Prepare(CFileItem& item)
{
  const std::string kodiPath = item.GetDynPath().empty() ? item.GetPath() : item.GetDynPath();
  const std::string path = FramePackedDisc(kodiPath);
  Finish(!path.empty());
  if (path.empty())
    return false;

  std::string root = URIUtils::HasExtension(path, ".iso") ? MountImage(path) : path;
  if (root.empty())
  {
    Finish();
    return false;
  }
  if (root.back() != '\\')
    root += '\\';

  const int playlist = FindStereoPlaylist(root);
  if (playlist < 0)
  {
    Finish();
    return false;
  }

  const std::string mpls = StringUtils::Format("{}BDMV\\PLAYLIST\\{:05}.mpls", root, playlist);
  item.SetPath(mpls);
  item.SetDynPath(mpls);
  item.SetProperty(PROPERTY, VALUE);
  CLog::Log(LOGINFO, "{} - playing 3D playlist {} frame packed", __FUNCTION__, mpls);
  return true;
}

bool CDSFramePacking::WillFramePack(const CFileItem& item)
{
  const std::string renderer = CServiceBroker::GetSettingsComponent()->GetSettings()->GetString(
      CSettings::SETTING_DSPLAYER_VIDEORENDERER);
  if (!StringUtils::EqualsNoCase(renderer, "madvr"))
    return false;

  // A library entry can name one of the disc's playlists, and DSPlayer opens the disc itself
  std::string path = item.GetDynPath().empty() ? item.GetPath() : item.GetDynPath();
  if (URIUtils::IsBlurayPath(path))
    path = URIUtils::GetDiscFile(path);
  return !FramePackedDisc(path).empty();
}

void CDSFramePacking::SetDecoder(IBaseFilter* decoder)
{
  std::unique_lock<CCriticalSection> lock(g_lock);

  if (Com::SComQIPtr<IMpcVideoDecFilter> filter = decoder)
    filter->SetActiveCodecs(filter->GetActiveCodecs() | CODEC_H264_MVC);

  Com::SComQIPtr<IMpcExFilterConfig> config = decoder;
  if (!config || FAILED(config->Flt_SetInt("mvc_mode", MvcMode())))
  {
    CLog::Log(LOGERROR, "{} - the decoder does not take an MVC output mode", __FUNCTION__);
    return;
  }

  g_decoder = config;
}

void CDSFramePacking::NoteGraphBuilt()
{
  std::unique_lock<CCriticalSection> lock(g_lock);
  if (!g_decoder)
  {
    LeaveGuiSplit();
    return;
  }

  // Only MVC is packed: a playlist that turned out to have no second view reaches the renderer
  // as an ordinary picture, and plays as one. Asked of the decoder: madVR's pins take locks its
  // render thread can hold while it waits for the application.
  int width = 0;
  int height = 0;
  Com::SComQIPtr<IBaseFilter> decoder = g_decoder.p;
  BeginEnumPins(decoder, pEP, pPin)
  {
    PIN_DIRECTION direction;
    AM_MEDIA_TYPE mt{};
    if (FAILED(pPin->QueryDirection(&direction)) || direction != PINDIR_OUTPUT ||
        FAILED(pPin->ConnectionMediaType(&mt)))
      continue;

    const BITMAPINFOHEADER* bih = nullptr;
    if (mt.formattype == FORMAT_VideoInfo2 && mt.cbFormat >= sizeof(VIDEOINFOHEADER2))
      bih = &reinterpret_cast<VIDEOINFOHEADER2*>(mt.pbFormat)->bmiHeader;
    else if (mt.formattype == FORMAT_VideoInfo && mt.cbFormat >= sizeof(VIDEOINFOHEADER))
      bih = &reinterpret_cast<VIDEOINFOHEADER*>(mt.pbFormat)->bmiHeader;
    if (bih)
    {
      width = bih->biWidth;
      height = std::abs(bih->biHeight);
    }
    FreeMediaType(mt);
    break;
  }
  EndEnumPins

  if (!IsFramePackedSize(width, height))
  {
    CLog::Log(LOGWARNING, "{} - the renderer gets {}x{}, not a frame packed picture", __FUNCTION__,
              width, height);
    LeaveGuiSplit();
    return;
  }

  g_active = true;
  // The GUI still split for the film played before is not noted again
  if (g_guiSplit)
    SetHomeProperties(true, g_swapEyes);
  CLog::Log(LOGINFO, "{} - frame packing {}x{}", __FUNCTION__, width, height);
}

bool CDSFramePacking::Active()
{
  return g_active;
}

RESOLUTION CDSFramePacking::DisplayMode(float fps, int videoWidth)
{
  if (fps <= 0.0f)
    fps = 24000.0f / 1001.0f;
  const bool video720p = videoWidth > 0 && videoWidth <= 1280;

  // The refresh rate closest to a multiple of the film's, then the mode of the film's own size,
  // then the lower rate. Taken from MPC-BE's FindFpDispMode.
  RESOLUTION best = RES_INVALID;
  float bestError = 0.0f;
  bool bestNative = false;
  float bestRate = 0.0f;
  CDisplaySettings& settings = CDisplaySettings::GetInstance();
  for (size_t i = RES_CUSTOM; i < settings.ResolutionInfoSize(); ++i)
  {
    const RESOLUTION_INFO& info = settings.GetResolutionInfo(static_cast<RESOLUTION>(i));
    if (!(info.dwFlags & D3DPRESENTFLAG_MODE3DTB) || (info.dwFlags & D3DPRESENTFLAG_INTERLACED) ||
        !IsFramePackedSize(info.iScreenWidth, info.iScreenHeight) || info.fRefreshRate <= 1.0f)
      continue;

    const float ratio = info.fRefreshRate / fps;
    const float multiple = std::max(1.0f, std::round(ratio));
    const float error = std::abs(ratio - multiple) / multiple;
    const bool native = (info.iScreenWidth == 1280) == video720p;

    bool better = best == RES_INVALID || error < bestError - 1e-4f;
    if (!better && error < bestError + 1e-4f)
      better = native != bestNative ? native : info.fRefreshRate < bestRate;

    if (better)
    {
      best = static_cast<RESOLUTION>(i);
      bestError = error;
      bestNative = native;
      bestRate = info.fRefreshRate;
    }
  }
  return best;
}

void CDSFramePacking::NoteGuiResolution(RESOLUTION res)
{
  std::unique_lock<CCriticalSection> lock(g_lock);
  if (!g_active || g_guiSplit)
    return;

  // The modes carry D3DPRESENTFLAG_MODE3DTB and the gap as blanking, see
  // CWinSystemWin32::UpdateResolutions, so the top-and-bottom GUI lands on the two views
  const RESOLUTION_INFO& info = CDisplaySettings::GetInstance().GetResolutionInfo(res);
  if (!(info.dwFlags & D3DPRESENTFLAG_MODE3DTB) ||
      !IsFramePackedSize(info.iScreenWidth, info.iScreenHeight))
    return;

  CServiceBroker::GetWinSystem()->GetGfxContext().SetStereoMode(RenderStereoMode::SPLIT_HORIZONTAL);
  g_guiSplit = true;
  SetHomeProperties(true, g_swapEyes);
  CLog::Log(LOGINFO, "{} - drawing the GUI for each eye in {}", __FUNCTION__, info.strMode);
}

bool CDSFramePacking::FillScreen(CRect& screen)
{
  if (!g_active)
    return false;

  const HWND window = CDSPlayer::GetDShWnd();
  MONITORINFO mi = {sizeof(mi)};
  if (!window || !GetMonitorInfo(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &mi))
    return false;

  const int width = mi.rcMonitor.right - mi.rcMonitor.left;
  const int height = mi.rcMonitor.bottom - mi.rcMonitor.top;

  // The video window is made at the size of the desktop, and a frame packing mode can be taller:
  // what it does not cover is not seen. Asynchronous, as the window belongs to another thread.
  RECT client{};
  if (GetClientRect(window, &client) && (client.right < width || client.bottom < height))
    SetWindowPos(window, nullptr, 0, 0, std::max<int>(client.right, width),
                 std::max<int>(client.bottom, height),
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);

  screen = CRect(0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height));
  return true;
}

bool CDSFramePacking::SwapEyes()
{
  std::unique_lock<CCriticalSection> lock(g_lock);
  if (!g_active || !g_decoder)
    return false;

  g_swapEyes = !g_swapEyes;
  g_decoder->Flt_SetInt("mvc_mode", MvcMode());
  SetHomeProperties(true, g_swapEyes);
  CLog::Log(LOGINFO, "{} - eyes {}", __FUNCTION__, g_swapEyes ? "swapped" : "as on the disc");
  return true;
}

void CDSFramePacking::ReleaseDecoder()
{
  std::unique_lock<CCriticalSection> lock(g_lock);
  g_decoder = nullptr;
}

void CDSFramePacking::Finish(bool keepGuiSplit)
{
  std::unique_lock<CCriticalSection> lock(g_lock);
  g_decoder = nullptr;

  if (g_active)
    SetHomeProperties(false, false);
  g_active = false;
  g_swapEyes = false;

  // Split off and on again between two frame packed films, the GUI changes size while nothing
  // plays, and Kodi reloads the skin in the middle of the second one starting
  if (!keepGuiSplit)
    LeaveGuiSplit();

  UnmountImage();
}
