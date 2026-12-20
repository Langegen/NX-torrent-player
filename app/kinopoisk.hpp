#pragma once

#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "content.hpp"
#include "tmdb.hpp"

// Alternative catalog client backed by Kinopoisk Unofficial API
// (kinopoiskapiunofficial.tech, v2.2 / v1), directly reachable in Russia
// without Cloudflare. Uses synthetic non-colliding IDs
// (content::makeKpSyntheticId) so bookmarks, history, sync, Jackett, Stremio,
// and Lampac/BWA online plugins interoperate cleanly.
namespace kinopoisk
{

// ---- pure: no network, no UI (tested on PC) ---------------------------------

// Maps a TMDB genre id (or -16 for anime) to a Kinopoisk genre id.
// When `liveGenres` (from /api/v2.2/films/filters) is non-empty, matches by
// exact Russian lowercase genre name first and falls back to the static map.
int tmdbGenreToKp(int tmdbGenreId,
                  const std::vector<std::pair<int, std::string>>& liveGenres = {});

// Parses /api/v2.2/films/filters -> vector of (id, lowercase Russian name).
std::vector<std::pair<int, std::string>> parseFiltersGenres(const std::string& json);

// Converts a TMDB-style ListQuery into a Kinopoisk API URL.
std::string listUrl(const std::string& apiBase, const tmdb::ListQuery& q, int page,
                    const std::vector<std::pair<int, std::string>>& liveGenres = {});

// Parses collection/filter (v2.2 "items") or search (v2.1 "films") JSON.
// forcedKind: -1 reads item type, 0 = all movies, 1 = all series.
std::vector<content::Item> parseList(const std::string& json, int forcedKind,
                                     int& totalPagesOut);

// Parses /api/v2.2/films/{id}, /api/v1/staff?filmId={id}, /similars, /seasons.
bool parseDetails(const std::string& filmJson, const std::string& staffJson,
                  const std::string& similarsJson, const std::string& seasonsJson,
                  content::Kind fallbackKind, content::Details& out);

// Extracts episodes for `seasonNumber` from /api/v2.2/films/{id}/seasons JSON.
std::vector<content::Episode> parseSeason(const std::string& seasonsJson,
                                          int seasonNumber);

// Extracts filmography items from /api/v1/staff/{id} JSON.
std::vector<content::Item> parsePersonCredits(const std::string& personJson,
                                              bool isDirector);

// Human-readable error text for a Kinopoisk HTTP response.
std::string errorMessage(const std::string& body, long status);

// ---- the app side -----------------------------------------------------------
#ifndef TMDB_NO_UI

bool active();      // config::get().catalogSource == "kinopoisk"
bool configured();  // !config::get().kpApiKey.empty()
std::string apiBase();

void fetchQueryAsync(const tmdb::ListQuery& q, int page,
                     std::function<void(tmdb::ListResult)> done);
void fetchDetailsAsync(content::Kind kind, int kpId,
                       std::function<void(tmdb::DetailsResult)> done);
void fetchSeasonAsync(int kpId, int season,
                      std::function<void(tmdb::SeasonResult)> done);
void fetchPersonCreditsAsync(int staffId, bool isDirector,
                             std::function<void(tmdb::ListResult)> done);

#endif  // TMDB_NO_UI

} // namespace kinopoisk
