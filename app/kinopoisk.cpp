#include "kinopoisk.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <set>
#include <sstream>

#include "http.hpp"
#include "json.hpp"

#ifndef TMDB_NO_UI
#include <sys/stat.h>

#include <chrono>
#include <ctime>
#include <thread>

#include <borealis.hpp>

#include "appdata.hpp"
#include "config.hpp"
#include "workers.hpp"
#endif

namespace kinopoisk
{

namespace
{

const char* const kDefaultApiBase = "https://kinopoiskapiunofficial.tech";
const char* const kDefaultPosterFullBase = "https://kinopoiskapiunofficial.tech/images/posters/kp/";
const char* const kDefaultPosterSmallBase = "https://kinopoiskapiunofficial.tech/images/posters/kp_small/";

// Russian genre strings as UTF-8 hex escapes so source encoding never drifts.
const char* const kRuAction      = "\xD0\xB1\xD0\xBE\xD0\xB5\xD0\xB2\xD0\xB8\xD0\xBA";
const char* const kRuAdventure   = "\xD0\xBF\xD1\x80\xD0\xB8\xD0\xBA\xD0\xBB\xD1\x8E\xD1\x87\xD0\xB5\xD0\xBD\xD0\xB8\xD1\x8F";
const char* const kRuAnimation   = "\xD0\xBC\xD1\x83\xD0\xBB\xD1\x8C\xD1\x82\xD1\x84\xD0\xB8\xD0\xBB\xD1\x8C\xD0\xBC";
const char* const kRuAnime       = "\xD0\xB0\xD0\xBD\xD0\xB8\xD0\xBC\xD0\xB5";
const char* const kRuComedy      = "\xD0\xBA\xD0\xBE\xD0\xBC\xD0\xB5\xD0\xB4\xD0\xB8\xD1\x8F";
const char* const kRuCrime       = "\xD0\xBA\xD1\x80\xD0\xB8\xD0\xBC\xD0\xB8\xD0\xBD\xD0\xB0\xD0\xBB";
const char* const kRuDoc         = "\xD0\xB4\xD0\xBE\xD0\xBA\xD1\x83\xD0\xBC\xD0\xB5\xD0\xBD\xD1\x82\xD0\xB0\xD0\xBB\xD1\x8C\xD0\xBD\xD1\x8B\xD0\xB9";
const char* const kRuDrama       = "\xD0\xB4\xD1\x80\xD0\xB0\xD0\xBC\xD0\xB0";
const char* const kRuFamily      = "\xD1\x81\xD0\xB5\xD0\xBC\xD0\xB5\xD0\xB9\xD0\xBD\xD1\x8B\xD0\xB9";
const char* const kRuFantasy     = "\xD1\x84\xD1\x8D\xD0\xBD\xD1\x82\xD0\xB5\xD0\xB7\xD0\xB8";
const char* const kRuHistory     = "\xD0\xB8\xD1\x81\xD1\x82\xD0\xBE\xD1\x80\xD0\xB8\xD1\x8F";
const char* const kRuHorror      = "\xD1\x83\xD0\xB6\xD0\xB0\xD1\x81\xD1\x8B";
const char* const kRuMusic       = "\xD0\xBC\xD1\x83\xD0\xB7\xD1\x8B\xD0\xBA\xD0\xB0";
const char* const kRuMystery     = "\xD0\xB4\xD0\xB5\xD1\x82\xD0\xB5\xD0\xBA\xD1\x82\xD0\xB8\xD0\xB2";
const char* const kRuRomance     = "\xD0\xBC\xD0\xB5\xD0\xBB\xD0\xBE\xD0\xB4\xD1\x80\xD0\xB0\xD0\xBC\xD0\xB0";
const char* const kRuSciFi       = "\xD1\x84\xD0\xB0\xD0\xBD\xD1\x82\xD0\xB0\xD1\x81\xD1\x82\xD0\xB8\xD0\xBA\xD0\xB0";
const char* const kRuThriller    = "\xD1\x82\xD1\x80\xD0\xB8\xD0\xBB\xD0\xBB\xD0\xB5\xD1\x80";
const char* const kRuWar         = "\xD0\xB2\xD0\xBE\xD0\xB5\xD0\xBD\xD0\xBD\xD1\x8B\xD0\xB9";
const char* const kRuWestern     = "\xD0\xB2\xD0\xB5\xD1\x81\xD1\x82\xD0\xB5\xD1\x80\xD0\xBD";
const char* const kRuKids        = "\xD0\xB4\xD0\xB5\xD1\x82\xD1\x81\xD0\xBA\xD0\xB8\xD0\xB9";
const char* const kRuJapan       = "\xD0\xAF\xD0\xBF\xD0\xBE\xD0\xBD\xD0\xB8\xD1\x8F";

struct GenreMapEntry
{
    int tmdbId;
    int defaultKpId;
    const char* ruName;
};

const GenreMapEntry kGenreMap[] = {
    { 28,    11, kRuAction },
    { 10759, 11, kRuAction },
    { 12,    7,  kRuAdventure },
    { 16,    18, kRuAnimation },
    { -16,   24, kRuAnime },
    { 35,    13, kRuComedy },
    { 80,    3,  kRuCrime },
    { 99,    22, kRuDoc },
    { 18,    2,  kRuDrama },
    { 10751, 19, kRuFamily },
    { 14,    12, kRuFantasy },
    { 10765, 12, kRuFantasy },
    { 36,    15, kRuHistory },
    { 27,    17, kRuHorror },
    { 10402, 16, kRuMusic },
    { 9648,  5,  kRuMystery },
    { 10749, 4,  kRuRomance },
    { 878,   6,  kRuSciFi },
    { 53,    1,  kRuThriller },
    { 10752, 14, kRuWar },
    { 10768, 14, kRuWar },
    { 37,    10, kRuWestern },
    { 10762, 33, kRuKids },
};

std::string stripTrailingSlash(std::string s)
{
    while (!s.empty() && (s.back() == '/' || s.back() == ' ')) s.pop_back();
    return s;
}

std::string lowerUtf8Simple(std::string s)
{
    // Lowercase ASCII + standard Russian Cyrillic capital letters (U+0410..U+042F, U+0401).
    for (size_t i = 0; i < s.size(); i++)
    {
        unsigned char c = (unsigned char)s[i];
        if (c >= 'A' && c <= 'Z')
        {
            s[i] = (char)(c + 32);
        }
        else if (c == 0xD0 && i + 1 < s.size())
        {
            unsigned char n = (unsigned char)s[i + 1];
            if (n == 0x81) { s[i] = (char)0xD1; s[i + 1] = (char)0x91; i++; }
            else if (n >= 0x90 && n <= 0x9F) { s[i + 1] = (char)(n + 0x20); i++; }
            else if (n >= 0xA0 && n <= 0xAF) { s[i] = (char)0xD1; s[i + 1] = (char)(n - 0x20); i++; }
        }
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t')) a++;
    return a ? s.substr(a) : s;
}

std::string paramOf(const tmdb::ListQuery& q, const char* key)
{
    for (const auto& p : q.params)
        if (p.first == key) return p.second;
    return "";
}

int parseYearVal(const std::string& top)
{
    long long y = json::integer(top, "year", 0);
    if (y >= 1888 && y <= 2100) return (int)y;
    std::string ys = json::str(top, "year");
    if (ys.size() >= 4 && std::isdigit((unsigned char)ys[0]))
    {
        int parsed = std::atoi(ys.c_str());
        if (parsed >= 1888 && parsed <= 2100) return parsed;
    }
    return 0;
}

double parseRatingVal(const std::string& top)
{
    double r = json::number(top, "ratingKinopoisk", 0.0);
    if (r > 0.05) return r;
    r = json::number(top, "ratingImdb", 0.0);
    if (r > 0.05) return r;
    std::string rs = json::str(top, "rating");
    if (!rs.empty() && rs.find('%') == std::string::npos && rs != "null")
    {
        double v = std::strtod(rs.c_str(), nullptr);
        if (v > 0.05 && v <= 10.0) return v;
    }
    return 0.0;
}

content::Kind kindFromType(const std::string& type, const std::string& top, int forcedKind)
{
    if (forcedKind == 0) return content::Kind::Movie;
    if (forcedKind == 1) return content::Kind::Series;
    if (type == "TV_SERIES" || type == "MINI_SERIES" || type == "TV_SHOW")
        return content::Kind::Series;
    if (json::boolean(top, "serial", false))
        return content::Kind::Series;
    return content::Kind::Movie;
}

void addReverseGenre(const std::string& ruName, content::Item& it)
{
    std::string low = lowerUtf8Simple(ruName);
    if (low.empty()) return;
    it.genres.push_back(ruName);
    if (low == kRuAnime)
    {
        if (std::find(it.genreIds.begin(), it.genreIds.end(), 16) == it.genreIds.end())
            it.genreIds.push_back(16);
        it.originalLanguage = "ja";
        return;
    }
    for (const auto& e : kGenreMap)
    {
        if (e.tmdbId > 0 && low == e.ruName)
        {
            if (std::find(it.genreIds.begin(), it.genreIds.end(), e.tmdbId) == it.genreIds.end())
                it.genreIds.push_back(e.tmdbId);
        }
    }
}

void readFilmCommon(const std::string& obj, int forcedKind, content::Item& it)
{
    std::string top = json::topLevel(obj);
    int kpId = (int)json::integer(top, "kinopoiskId", json::integer(top, "filmId", 0));
    if (kpId <= 0) kpId = (int)json::integer(top, "id", 0);

    std::string type = json::str(top, "type");
    it.kind = kindFromType(type, top, forcedKind);
    it.kpId = kpId;
    it.tmdbId = content::makeKpSyntheticId(kpId);
    it.imdbId = json::str(top, "imdbId");
    if (it.imdbId == "null") it.imdbId.clear();

    std::string nameRu   = json::str(top, "nameRu");
    std::string nameOrig = json::str(top, "nameOriginal");
    std::string nameEn   = json::str(top, "nameEn");
    if (nameRu == "null") nameRu.clear();
    if (nameOrig == "null") nameOrig.clear();
    if (nameEn == "null") nameEn.clear();

    it.title = !nameRu.empty() ? nameRu : (!nameOrig.empty() ? nameOrig : nameEn);
    it.originalTitle = !nameOrig.empty() ? nameOrig : nameEn;
    it.englishTitle = !nameEn.empty() ? nameEn : nameOrig;
    if (tmdb::hasUnsupportedGlyphs(it.title))
    {
        std::string clean = tmdb::sanitizeRenderable(it.title);
        if (!clean.empty()) it.title = clean;
    }

    int yr = parseYearVal(top);
    if (yr > 0)
    {
        it.year = std::to_string(yr);
        it.date = it.year;
    }

    it.overview = json::str(top, "description");
    if (it.overview.empty() || it.overview == "null")
        it.overview = json::str(top, "shortDescription");
    if (it.overview == "null" || tmdb::hasUnsupportedGlyphs(it.overview))
        it.overview.clear();

    std::string full    = json::str(top, "posterUrl");
    std::string preview = json::str(top, "posterUrlPreview");
    std::string cover   = json::str(top, "coverUrl");
    if (full == "null") full.clear();
    if (preview == "null") preview.clear();
    if (cover == "null") cover.clear();
    it.posterUrl      = !preview.empty() ? preview : full;
    it.posterUrlLarge = !full.empty() ? full : preview;
    it.backdropUrl    = cover;

    it.rating = parseRatingVal(top);
    it.runtimeMin = (int)json::integer(top, "filmLength", 0);

    for (const auto& gobj : json::objects(obj, "genres"))
    {
        std::string g = json::str(gobj, "genre");
        addReverseGenre(g, it);
    }
    for (const auto& cobj : json::objects(obj, "countries"))
    {
        std::string c = json::str(cobj, "country");
        if (c == kRuJapan) it.originalLanguage = "ja";
    }
}

} // namespace

// ============================================================================
// Pure
// ============================================================================

int tmdbGenreToKp(int tmdbGenreId,
                  const std::vector<std::pair<int, std::string>>& liveGenres)
{
    const char* targetName = nullptr;
    int fallbackId = 0;
    for (const auto& e : kGenreMap)
    {
        if (e.tmdbId == tmdbGenreId)
        {
            targetName = e.ruName;
            fallbackId = e.defaultKpId;
            break;
        }
    }
    if (targetName && !liveGenres.empty())
    {
        for (const auto& g : liveGenres)
            if (g.second == targetName) return g.first;
    }
    return fallbackId;
}

std::vector<std::pair<int, std::string>> parseFiltersGenres(const std::string& body)
{
    std::vector<std::pair<int, std::string>> out;
    for (const auto& obj : json::objects(body, "genres"))
    {
        int id = (int)json::integer(obj, "id", 0);
        std::string name = lowerUtf8Simple(json::str(obj, "genre"));
        if (id > 0 && !name.empty()) out.push_back({ id, name });
    }
    return out;
}

std::string listUrl(const std::string& apiBaseIn, const tmdb::ListQuery& q, int page,
                    const std::vector<std::pair<int, std::string>>& liveGenres)
{
    std::string base = stripTrailingSlash(apiBaseIn.empty() ? kDefaultApiBase : apiBaseIn);
    if (page < 1) page = 1;
    std::string p = q.path;

    auto collection = [&](const char* type) {
        return base + "/api/v2.2/films/collections?type=" + type + "&page=" + std::to_string(page);
    };

    if (p == "/trending/all/week") return collection("TOP_POPULAR_ALL");
    if (p == "/movie/popular")     return collection("TOP_POPULAR_MOVIES");
    if (p == "/tv/popular")        return collection("POPULAR_SERIES");
    if (p == "/movie/top_rated")   return collection("TOP_250_MOVIES");
    if (p == "/tv/top_rated")      return collection("TOP_250_TV_SHOWS");
    if (p == "/movie/now_playing" || p == "/movie/upcoming")
        return collection("CLOSES_RELEASES");
    if (p == "/tv/on_the_air")
        return base + "/api/v2.2/films?type=TV_SERIES&order=YEAR&ratingFrom=6&page=" + std::to_string(page);

    if (p.rfind("/search/", 0) == 0)
    {
        std::string kw = paramOf(q, "query");
        const char* type = (q.kind == 0) ? "FILM" : (q.kind == 1) ? "TV_SERIES" : "ALL";
        std::string url = base + "/api/v2.2/films?keyword=" + http::urlEncode(kw) +
                          "&type=" + type + "&order=NUM_VOTE";
        std::string yr = paramOf(q, q.kind == 1 ? "first_air_date_year" : "primary_release_year");
        if (yr.size() == 4 && std::isdigit((unsigned char)yr[0]))
            url += "&yearFrom=" + yr + "&yearTo=" + yr;
        url += "&page=" + std::to_string(page);
        return url;
    }

    // /discover/movie or /discover/tv
    bool tv = (p == "/discover/tv") || (q.kind == 1);
    std::string url = base + "/api/v2.2/films?type=" + (tv ? "TV_SERIES" : "FILM");

    std::string lang = paramOf(q, "with_original_language");
    std::string wg = paramOf(q, "with_genres");
    int kpGenre = 0;
    if (lang == "ja")
    {
        kpGenre = tmdbGenreToKp(-16, liveGenres);
    }
    else if (!wg.empty())
    {
        int tmdbG = std::atoi(wg.c_str());
        if (tmdbG > 0) kpGenre = tmdbGenreToKp(tmdbG, liveGenres);
    }
    if (kpGenre > 0) url += "&genres=" + std::to_string(kpGenre);

    std::string yFrom = paramOf(q, tv ? "first_air_date.gte" : "primary_release_date.gte");
    if (yFrom.size() >= 4 && std::isdigit((unsigned char)yFrom[0]))
        url += "&yearFrom=" + yFrom.substr(0, 4);
    std::string yTo = paramOf(q, tv ? "first_air_date.lte" : "primary_release_date.lte");
    if (yTo.size() >= 4 && std::isdigit((unsigned char)yTo[0]))
        url += "&yearTo=" + yTo.substr(0, 4);

    std::string sortBy = paramOf(q, "sort_by");
    const char* order = "NUM_VOTE";
    if (sortBy == "vote_average.desc")
        order = "RATING";
    else if (sortBy.find("date.desc") != std::string::npos)
        order = "YEAR";
    url += std::string("&order=") + order;

    url += "&page=" + std::to_string(page);
    return url;
}

std::vector<content::Item> parseList(const std::string& body, int forcedKind,
                                     int& totalPagesOut)
{
    std::string top = json::topLevel(body);
    long long tp = json::integer(top, "totalPages", -1);
    if (tp < 0) tp = json::integer(top, "pagesCount", 1);
    totalPagesOut = tp >= 1 ? (int)tp : 1;

    std::vector<std::string> objs = json::objects(body, "items");
    if (objs.empty()) objs = json::objects(body, "films");

    std::vector<content::Item> out;
    for (const auto& obj : objs)
    {
        content::Item it;
        readFilmCommon(obj, forcedKind, it);
        if (it.kpId <= 0 || it.title.empty()) continue;
        out.push_back(std::move(it));
    }
    return out;
}

bool parseDetails(const std::string& filmJson, const std::string& staffJson,
                  const std::string& similarsJson, const std::string& seasonsJson,
                  content::Kind fallbackKind, content::Details& out)
{
    out = content::Details();
    std::string top = json::topLevel(filmJson);
    int kpId = (int)json::integer(top, "kinopoiskId", json::integer(top, "filmId", 0));
    if (kpId <= 0) return false;

    std::string type = json::str(top, "type");
    bool isSeries = (type == "TV_SERIES" || type == "MINI_SERIES" || type == "TV_SHOW" ||
                     json::boolean(top, "serial", false));
    int forcedKind = -1;
    if (type.empty()) forcedKind = (fallbackKind == content::Kind::Series) ? 1 : 0;

    readFilmCommon(filmJson, forcedKind, out.item);
    if (type.empty()) out.item.kind = fallbackKind;
    else if (isSeries) out.item.kind = content::Kind::Series;

    if (out.item.isSeries())
    {
        std::string prodStatus = json::str(top, "productionStatus");
        if (json::boolean(top, "completed", false))
            out.item.seriesStatus = "Ended";
        else if (!prodStatus.empty() && prodStatus != "null")
            out.item.seriesStatus = prodStatus;
    }

    if (!staffJson.empty())
    {
        std::vector<content::Person> producers;
        for (const auto& obj : json::arrayObjects(staffJson))
        {
            std::string pt = json::topLevel(obj);
            int staffId = (int)json::integer(pt, "staffId", 0);
            if (staffId <= 0) continue;
            std::string key = json::str(pt, "professionKey");
            std::string name = json::str(pt, "nameRu");
            if (name.empty() || name == "null") name = json::str(pt, "nameEn");
            if (name.empty() || name == "null") continue;
            if (tmdb::hasUnsupportedGlyphs(name))
            {
                std::string clean = tmdb::sanitizeRenderable(name);
                if (!clean.empty()) name = clean;
            }
            content::Person p;
            p.id = content::makeKpSyntheticId(staffId);
            p.name = name;
            p.role = json::str(pt, "description");
            if (p.role == "null") p.role.clear();
            p.profileUrl = json::str(pt, "posterUrl");
            if (p.profileUrl == "null") p.profileUrl.clear();

            if (key == "DIRECTOR")
            {
                if (out.directors.size() < 4)
                {
                    p.role = "Director";
                    out.directors.push_back(std::move(p));
                }
            }
            else if (key == "PRODUCER")
            {
                if (producers.size() < 3)
                {
                    p.role = "Producer";
                    producers.push_back(std::move(p));
                }
            }
            else if (key == "ACTOR")
            {
                if (out.cast.size() < 16) out.cast.push_back(std::move(p));
            }
        }
        if (out.directors.empty() && !producers.empty())
            out.directors = std::move(producers);
    }

    if (!similarsJson.empty())
    {
        int tp = 1;
        auto sim = parseList(similarsJson, out.item.isSeries() ? 1 : 0, tp);
        if (sim.size() > 20) sim.resize(20);
        out.similar = std::move(sim);
    }

    if (out.item.isSeries() && !seasonsJson.empty())
    {
        for (const auto& sObj : json::objects(seasonsJson, "items"))
        {
            std::string stop = json::topLevel(sObj);
            int num = (int)json::integer(stop, "number", 0);
            if (num <= 0) continue;
            auto eps = json::objects(sObj, "episodes");
            content::Season se;
            se.number = num;
            se.episodeCount = (int)eps.size();
            se.name = "Season " + std::to_string(num);
            if (!eps.empty())
            {
                std::string d = json::str(json::topLevel(eps[0]), "releaseDate");
                if (d != "null") se.airDate = d;
            }
            out.seasons.push_back(std::move(se));
        }
        std::sort(out.seasons.begin(), out.seasons.end(),
                  [](const content::Season& a, const content::Season& b) {
                      return a.number < b.number;
                  });
        out.item.seasonCount = (int)out.seasons.size();
    }

    return true;
}

std::vector<content::Episode> parseSeason(const std::string& seasonsJson,
                                          int seasonNumber)
{
    std::vector<content::Episode> out;
    for (const auto& sObj : json::objects(seasonsJson, "items"))
    {
        std::string stop = json::topLevel(sObj);
        if ((int)json::integer(stop, "number", 0) != seasonNumber) continue;
        for (const auto& eObj : json::objects(sObj, "episodes"))
        {
            std::string etop = json::topLevel(eObj);
            content::Episode ep;
            ep.season = (int)json::integer(etop, "seasonNumber", seasonNumber);
            ep.number = (int)json::integer(etop, "episodeNumber", 0);
            if (ep.number <= 0) continue;
            ep.title = json::str(etop, "nameRu");
            if (ep.title.empty() || ep.title == "null") ep.title = json::str(etop, "nameEn");
            if (ep.title.empty() || ep.title == "null") ep.title = "Episode " + std::to_string(ep.number);
            ep.overview = json::str(etop, "synopsis");
            if (ep.overview == "null") ep.overview.clear();
            ep.airDate = json::str(etop, "releaseDate");
            if (ep.airDate == "null") ep.airDate.clear();
            out.push_back(std::move(ep));
        }
        break;
    }
    std::sort(out.begin(), out.end(),
              [](const content::Episode& a, const content::Episode& b) {
                  return a.number < b.number;
              });
    return out;
}

std::vector<content::Item> parsePersonCredits(const std::string& personJson,
                                              bool isDirector)
{
    auto collect = [&](bool filterRole) {
        std::vector<content::Item> items;
        std::set<int> seen;
        for (const auto& obj : json::objects(personJson, "films"))
        {
            std::string top = json::topLevel(obj);
            int filmId = (int)json::integer(top, "filmId", 0);
            if (filmId <= 0 || seen.count(filmId)) continue;
            std::string pk = json::str(top, "professionKey");
            if (filterRole)
            {
                if (isDirector)
                {
                    if (pk != "DIRECTOR" && pk != "PRODUCER") continue;
                }
                else
                {
                    if (pk != "ACTOR") continue;
                }
            }
            std::string nameRu = json::str(top, "nameRu");
            std::string nameEn = json::str(top, "nameEn");
            if (nameRu == "null") nameRu.clear();
            if (nameEn == "null") nameEn.clear();
            std::string title = !nameRu.empty() ? nameRu : nameEn;
            if (title.empty()) continue;

            content::Item it;
            it.kind = content::Kind::Movie;
            it.kpId = filmId;
            it.tmdbId = content::makeKpSyntheticId(filmId);
            it.title = title;
            it.originalTitle = nameEn;
            it.englishTitle = nameEn;
            int yr = parseYearVal(top);
            if (yr > 0)
            {
                it.year = std::to_string(yr);
                it.date = it.year;
            }
            it.rating = parseRatingVal(top);
            it.posterUrl = std::string(kDefaultPosterSmallBase) + std::to_string(filmId) + ".jpg";
            it.posterUrlLarge = std::string(kDefaultPosterFullBase) + std::to_string(filmId) + ".jpg";
            seen.insert(filmId);
            items.push_back(std::move(it));
        }
        return items;
    };

    auto out = collect(true);
    if (out.empty()) out = collect(false);
    std::sort(out.begin(), out.end(),
              [](const content::Item& a, const content::Item& b) {
                  if (a.rating != b.rating) return a.rating > b.rating;
                  return a.year > b.year;
              });
    if (out.size() > 60) out.resize(60);
    return out;
}

std::string errorMessage(const std::string& body, long status)
{
    if (status == 401) return "Kinopoisk: invalid API key";
    if (status == 402) return "Kinopoisk: daily request limit reached";
    if (status == 429) return "Kinopoisk: too many requests";
    std::string msg = json::str(body, "message");
    if (!msg.empty() && msg != "null") return "Kinopoisk: " + msg;
    if (status != 0 && (status < 200 || status >= 300))
        return "Kinopoisk HTTP " + std::to_string(status);
    return "";
}

// ============================================================================
// The app side
// ============================================================================
#ifndef TMDB_NO_UI

bool active() { return config::get().catalogSource == "kinopoisk"; }
bool configured() { return !config::get().kpApiKey.empty(); }

std::string apiBase()
{
    std::string b = stripTrailingSlash(config::get().kpApiUrl);
    return b.empty() ? std::string(kDefaultApiBase) : b;
}

namespace
{

constexpr long kListTtl    = 6 * 3600;
constexpr long kDetailsTtl = 3 * 24 * 3600;
constexpr long kSeriesTtl  = 12 * 3600;
constexpr long kSearchTtl  = 3600;
constexpr long kFiltersTtl = 30 * 24 * 3600;

std::mutex g_genresLock;
std::vector<std::pair<int, std::string>> g_liveGenres;
bool g_genresLoaded = false;

std::string kpCachePath(const std::string& url)
{
    return std::string(APPDATA_TMDB) + "/kp_" + tmdb::cacheKey(url) + ".json";
}

bool readFile(const std::string& path, std::string& out)
{
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    char buf[4096];
    size_t n;
    out.clear();
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    std::fclose(f);
    return !out.empty();
}

bool kpFetchCached(const std::string& url, const std::string& apiKey, long ttlSec,
                   std::string& body, std::string& err, long* statusOut = nullptr)
{
    if (statusOut) *statusOut = 0;
    std::string path = kpCachePath(url);
    struct stat st;
    bool have = stat(path.c_str(), &st) == 0;
    if (have && std::time(nullptr) - st.st_mtime < ttlSec && readFile(path, body))
    {
        if (statusOut) *statusOut = 200;
        return true;
    }

    http::RequestOptions opt;
    opt.timeoutSec = 20;
    opt.headers = { "X-API-KEY: " + apiKey, "Accept: application/json" };

    std::string resp;
    long status = 0;
    bool ok = http::request(url, opt, resp, err, &status);
    if (!ok)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
        resp.clear();
        status = 0;
        ok = http::request(url, opt, resp, err, &status);
    }
    if (statusOut) *statusOut = status;
    if (ok)
    {
        std::string apiErr = errorMessage(resp, status);
        if (!apiErr.empty())
        {
            err = apiErr;
            ok = false;
        }
    }
    if (ok)
    {
        mkdir(APPDATA_TMDB, 0777);
        std::string tmp = path + "." +
                          std::to_string(std::hash<std::thread::id>()(std::this_thread::get_id()) %
                                         100000) +
                          ".tmp";
        bool written = false;
        if (FILE* f = std::fopen(tmp.c_str(), "wb"))
        {
            written = std::fwrite(resp.data(), 1, resp.size(), f) == resp.size();
            written = std::fclose(f) == 0 && written;
        }
        if (written)
        {
            std::remove(path.c_str());
            written = std::rename(tmp.c_str(), path.c_str()) == 0;
        }
        if (!written) std::remove(tmp.c_str());
        body = std::move(resp);
        return true;
    }
    if (have && readFile(path, body))
    {
        brls::Logger::info("[kinopoisk] offline, using cached answer ({})", err);
        if (statusOut) *statusOut = 200;
        return true;
    }
    return false;
}

std::vector<std::pair<int, std::string>> ensureLiveGenres(const std::string& base,
                                                          const std::string& apiKey)
{
    {
        std::lock_guard<std::mutex> g(g_genresLock);
        if (g_genresLoaded) return g_liveGenres;
    }
    std::string body, err;
    if (kpFetchCached(base + "/api/v2.2/films/filters", apiKey, kFiltersTtl, body, err))
    {
        auto parsed = parseFiltersGenres(body);
        if (!parsed.empty())
        {
            std::lock_guard<std::mutex> g(g_genresLock);
            g_liveGenres = parsed;
            g_genresLoaded = true;
            return g_liveGenres;
        }
    }
    return {};
}

bool queryUsesGenres(const tmdb::ListQuery& q)
{
    for (const auto& p : q.params)
        if (p.first == "with_genres" || p.first == "with_original_language")
            return true;
    return false;
}

} // namespace

void fetchQueryAsync(const tmdb::ListQuery& q, int page,
                     std::function<void(tmdb::ListResult)> done)
{
    std::string key = config::get().kpApiKey;
    std::string base = apiBase();
    if (key.empty())
    {
        tmdb::ListResult r;
        r.error = "no Kinopoisk API key";
        done(r);
        return;
    }
    workers::run([q, page, key, base, done]() {
        tmdb::ListResult r;
        std::vector<std::pair<int, std::string>> genres;
        if (queryUsesGenres(q)) genres = ensureLiveGenres(base, key);

        std::string url = listUrl(base, q, page, genres);
        long ttl = q.path.rfind("/search/", 0) == 0 ? kSearchTtl : kListTtl;
        std::string body;
        if (kpFetchCached(url, key, ttl, body, r.error))
        {
            int tp = 1;
            r.items = parseList(body, q.kind, tp);
            r.ok = true;
            r.page = page < 1 ? 1 : page;
            r.totalPages = tp;
        }
        brls::sync([done, r]() { done(r); });
    });
}

void fetchDetailsAsync(content::Kind kind, int kpId,
                       std::function<void(tmdb::DetailsResult)> done)
{
    std::string key = config::get().kpApiKey;
    std::string base = apiBase();
    if (key.empty())
    {
        tmdb::DetailsResult r;
        r.error = "no Kinopoisk API key";
        done(r);
        return;
    }
    workers::run([kind, kpId, key, base, done]() {
        tmdb::DetailsResult r;
        std::string filmBody;
        long ttl = (kind == content::Kind::Series) ? kSeriesTtl : kDetailsTtl;
        std::string idStr = std::to_string(kpId);
        if (!kpFetchCached(base + "/api/v2.2/films/" + idStr, key, ttl, filmBody, r.error))
        {
            brls::sync([done, r]() { done(r); });
            return;
        }

        // Secondary calls are best-effort so a hit daily quota on staff/similars
        // does not break opening the card itself.
        std::string staffBody, similarsBody, seasonsBody, ignErr;
        kpFetchCached(base + "/api/v1/staff?filmId=" + idStr, key, kDetailsTtl, staffBody, ignErr);
        kpFetchCached(base + "/api/v2.2/films/" + idStr + "/similars", key, kDetailsTtl, similarsBody, ignErr);
        bool looksSeries = (kind == content::Kind::Series) ||
                           json::boolean(json::topLevel(filmBody), "serial", false);
        if (looksSeries)
            kpFetchCached(base + "/api/v2.2/films/" + idStr + "/seasons", key, kSeriesTtl, seasonsBody, ignErr);

        r.ok = parseDetails(filmBody, staffBody, similarsBody, seasonsBody, kind, r.details);
        if (!r.ok) r.error = "unexpected answer from Kinopoisk";
        brls::sync([done, r]() { done(r); });
    });
}

void fetchSeasonAsync(int kpId, int season,
                      std::function<void(tmdb::SeasonResult)> done)
{
    std::string key = config::get().kpApiKey;
    std::string base = apiBase();
    if (key.empty())
    {
        tmdb::SeasonResult r;
        r.error = "no Kinopoisk API key";
        done(r);
        return;
    }
    workers::run([kpId, season, key, base, done]() {
        tmdb::SeasonResult r;
        std::string body;
        std::string url = base + "/api/v2.2/films/" + std::to_string(kpId) + "/seasons";
        if (kpFetchCached(url, key, kSeriesTtl, body, r.error))
        {
            r.episodes = parseSeason(body, season);
            r.ok = true;
        }
        brls::sync([done, r]() { done(r); });
    });
}

void fetchPersonCreditsAsync(int staffId, bool isDirector,
                             std::function<void(tmdb::ListResult)> done)
{
    std::string key = config::get().kpApiKey;
    std::string base = apiBase();
    if (key.empty())
    {
        tmdb::ListResult r;
        r.error = "no Kinopoisk API key";
        done(r);
        return;
    }
    workers::run([staffId, isDirector, key, base, done]() {
        tmdb::ListResult r;
        std::string body;
        std::string url = base + "/api/v1/staff/" + std::to_string(staffId);
        if (kpFetchCached(url, key, kDetailsTtl, body, r.error))
        {
            r.items = parsePersonCredits(body, isDirector);
            r.ok = true;
            r.page = 1;
            r.totalPages = 1;
        }
        brls::sync([done, r]() { done(r); });
    });
}

#endif  // TMDB_NO_UI

} // namespace kinopoisk
