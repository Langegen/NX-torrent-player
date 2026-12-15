#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "jackett.hpp"
#include "player.hpp"  // PlayerArt, WatchInfo

// Playing a torrent that is not open yet: a Jackett result (a link to a
// .torrent, or a magnet) or a bare magnet. A "Preparing torrent..." dialog
// (cancellable) covers the download / metadata fetch; then the file to play
// is picked:
//   - the hint names an episode and one file matches it -> that file, no
//     question asked (a season pack opened from the card's episode);
//   - one video only -> that one;
//   - otherwise the file picker.
struct PlayHint
{
    std::string title;       // shown while loading, and in the picker
    int season  = 0;         // > 0 with episode: pick that file in a pack
    int episode = 0;
    PlayerArt art;
    WatchInfo watch;
    std::string sourceType = "Jackett";
};

void playJackettItem(const jackett::Item& item, const PlayHint& hint);
void playMagnet(const std::string& magnet, const PlayHint& hint);

// Queue a torrent / magnet / local .torrent file for downloading to local
// storage (checks FAT32 4 GB limit and free space; shows file picker for packs).
void downloadJackettItem(const jackett::Item& item, const PlayHint& hint);
void downloadMagnet(const std::string& magnet, const PlayHint& hint);
void downloadTorrentFile(const std::string& path, const PlayHint& hint);

// One file of a torrent.
struct VideoFile
{
    int index = -1;    // in the torrent's own file order (the engine's index)
    std::string name;  // label: the file name, with its folder when names repeat
    std::string path;  // the path inside the torrent
    int64_t length = 0;
};

// The video files among `files` (only index/path/length need be set), labelled
// and in natural order -- the file picker's list, and the player's episodes.
std::vector<VideoFile> videoFilesOf(const std::vector<VideoFile>& files);
