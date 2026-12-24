#pragma once

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <string>
#include <vector>

// What the catalog screens (home, card) show, independent of where it came
// from. TMDB fills it today; the IMDb id is the bridge to everything that keys
// on it (Stremio addons, Cinemeta).
namespace content
{

constexpr int kKpIdBase = 1000000000;
inline bool isKpSyntheticId(int id) { return id >= kKpIdBase; }
inline int kpIdFromSynthetic(int id) { return isKpSyntheticId(id) ? (id - kKpIdBase) : 0; }
inline int makeKpSyntheticId(int kpId) { return kpId > 0 ? (kKpIdBase + kpId) : 0; }

enum class Kind
{
    Movie,
    Series,
};

struct Item
{
    Kind kind = Kind::Movie;
    int tmdbId = 0;
    int kpId = 0;
    std::string imdbId;         // "tt1234567"; often only known after details
    std::string title;          // in the UI language when TMDB has it
    std::string originalTitle;
    std::string englishTitle;   // from TMDB translations when available
    std::string originalLanguage;  // "ja", "en": TMDB's original_language
    std::string year;           // "2024"; "" when unknown
    std::string date;           // "2024-02-27" (release / first air date)
    std::string overview;
    std::string posterUrl;      // small, for lists
    std::string posterUrlLarge; // for the card
    std::string backdropUrl;    // full width, for the card background
    double rating = 0.0;        // 0..10, 0 = none
    std::vector<std::string> genres;  // names; details only
    std::vector<int> genreIds;        // TMDB genre ids; lists only
    int runtimeMin = 0;               // film length or a typical episode
    int seasonCount = 0;              // series only
    double popularity = 0.0;
    std::string seriesStatus;         // TMDB "status" ("Returning Series", "Ended", ...)
    int nextEpSeason = 0;             // TMDB next_episode_to_air
    int nextEpNumber = 0;
    std::string nextEpAirDate;        // "YYYY-MM-DD"
    std::string nextEpName;

    bool isSeries() const { return kind == Kind::Series; }
    // "movie" / "series": Stremio's names for the two.
    const char* stremioType() const { return isSeries() ? "series" : "movie"; }
    // A stable id for caches (posters): "tmdb_movie_123" or "kp_movie_301".
    std::string key() const
    {
        if (isKpSyntheticId(tmdbId))
            return std::string(isSeries() ? "kp_tv_" : "kp_movie_") +
                   std::to_string(kpIdFromSynthetic(tmdbId));
        return std::string(isSeries() ? "tmdb_tv_" : "tmdb_movie_") +
               std::to_string(tmdbId);
    }
};

struct Season
{
    int number = 0;            // 0 = specials
    std::string name;
    int episodeCount = 0;
    std::string airDate;
    std::string posterUrl;
};

struct Episode
{
    int season = 0;
    int number = 0;
    std::string title;
    std::string overview;
    std::string airDate;
    std::string stillUrl;
    int runtimeMin = 0;

    // Stremio's id for it: "tt1234567:1:3". "" without the show's IMDb id.
    std::string stremioId(const std::string& showImdb) const
    {
        if (showImdb.empty()) return "";
        return showImdb + ":" + std::to_string(season) + ":" + std::to_string(number);
    }
};

struct Person
{
    int id = 0;
    std::string name;
    std::string role;        // character name for actors, or job/role for crew ("Director", "Creator")
    std::string profileUrl;  // TMDB image URL
    std::string key() const
    {
        if (isKpSyntheticId(id))
            return "kp_person_" + std::to_string(kpIdFromSynthetic(id));
        return "tmdb_person_" + std::to_string(id);
    }
};

// A film or a show with everything the card needs.
struct Details
{
    Item item;
    std::vector<Season> seasons;     // series only, specials last
    std::vector<Person> directors;   // directors / creators
    std::vector<Person> cast;        // actors
    std::vector<Item> similar;       // TMDB's recommendations, same kind
};

// Parses the leading "YYYY-MM-DD" from an ISO date (accepts trailing "T...").
inline bool parseIsoDate(const std::string& iso, int& y, int& m, int& d)
{
    if (iso.size() < 10 || iso[4] != '-' || iso[7] != '-') return false;
    for (int i : { 0, 1, 2, 3, 5, 6, 8, 9 })
        if (iso[(size_t)i] < '0' || iso[(size_t)i] > '9') return false;
    y = std::atoi(iso.c_str());
    m = std::atoi(iso.c_str() + 5);
    d = std::atoi(iso.c_str() + 8);
    return y >= 1900 && y <= 2200 && m >= 1 && m <= 12 && d >= 1 && d <= 31;
}

// Formats "YYYY-MM-DD" (or ISO-8601) into a compact localized date string:
//   ru -> "19 дек 2026"
//   uk -> "19 гру 2026"
//   fr -> "19 déc. 2026"
//   en -> "Dec 19, 2026"
inline std::string formatAirDate(const std::string& iso, const std::string& lang = "en")
{
    int y = 0, m = 0, d = 0;
    if (!parseIsoDate(iso, y, m, d))
    {
        // Fallback: 4-digit year prefix if present.
        if (iso.size() >= 4 && iso[0] >= '1' && iso[0] <= '2' &&
            iso[1] >= '0' && iso[1] <= '9' && iso[2] >= '0' && iso[2] <= '9' &&
            iso[3] >= '0' && iso[3] <= '9')
            return iso.substr(0, 4);
        return "";
    }
    char buf[48];
    if (lang == "ru")
    {
        static const char* const kRu[] = {
            "\xD1\x8F\xD0\xBD\xD0\xB2", "\xD1\x84\xD0\xB5\xD0\xB2",
            "\xD0\xBC\xD0\xB0\xD1\x80", "\xD0\xB0\xD0\xBF\xD1\x80",
            "\xD0\xBC\xD0\xB0\xD1\x8F", "\xD0\xB8\xD1\x8E\xD0\xBD",
            "\xD0\xB8\xD1\x8E\xD0\xBB", "\xD0\xB0\xD0\xB2\xD0\xB3",
            "\xD1\x81\xD0\xB5\xD0\xBD", "\xD0\xBE\xD0\xBA\xD1\x82",
            "\xD0\xBD\xD0\xBE\xD1\x8F", "\xD0\xB4\xD0\xB5\xD0\xBA"
        };
        std::snprintf(buf, sizeof(buf), "%d %s %d", d, kRu[m - 1], y);
    }
    else if (lang == "uk")
    {
        static const char* const kUk[] = {
            "січ", "лют", "бер", "кві", "тра", "чер",
            "лип", "сер", "вер", "жов", "лис", "гру"
        };
        std::snprintf(buf, sizeof(buf), "%d %s %d", d, kUk[m - 1], y);
    }
    else if (lang == "fr")
    {
        static const char* const kFr[] = {
            "janv.", "f\xC3\xA9vr.", "mars", "avr.", "mai", "juin",
            "juil.", "ao\xC3\xBBt", "sept.", "oct.", "nov.", "d\xC3\xA9""c."
        };
        std::snprintf(buf, sizeof(buf), "%d %s %d", d, kFr[m - 1], y);
    }
    else
    {
        static const char* const kEn[] = {
            "Jan", "Feb", "Mar", "Apr", "May", "Jun",
            "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
        };
        std::snprintf(buf, sizeof(buf), "%s %d, %d", kEn[m - 1], d, y);
    }
    return buf;
}

// True when `iso` is strictly after today's local date. `todayYmd` (YYYYMMDD)
// overrides the system clock for unit tests. Returns false when the console
// clock is unset (< 2020) so old episodes are never mislabelled as upcoming.
inline bool isFutureAirDate(const std::string& iso, int todayYmd = 0)
{
    int y = 0, m = 0, d = 0;
    if (!parseIsoDate(iso, y, m, d)) return false;
    int ymd = y * 10000 + m * 100 + d;
    if (todayYmd <= 0)
    {
        std::time_t now = std::time(nullptr);
        struct std::tm* lt = std::localtime(&now);
        if (!lt) return false;
        int cy = lt->tm_year + 1900;
        if (cy < 2020) return false;
        todayYmd = cy * 10000 + (lt->tm_mon + 1) * 100 + lt->tm_mday;
    }
    return ymd > todayYmd;
}

} // namespace content
