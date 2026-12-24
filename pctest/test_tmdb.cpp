// Offline tests for the TMDB client's pure half (app/tmdb.cpp built with
// TMDB_NO_UI) and the JSON helpers it relies on. The fixtures are trimmed
// copies of real TMDB answers, keeping the parts that trip a naive reader:
// "name" inside created_by / genres / last_episode_to_air before the show's
// own, people in a multi search, a series' specials season.

#include <cctype>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "http.hpp"
#include "json.hpp"
#include "kinopoisk.hpp"
#include "tmdb.hpp"

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "      FAILED %s:%d: %s\n", __FILE__,       \
                         __LINE__, #cond);                                   \
            std::exit(1);                                                    \
        }                                                                    \
    } while (0)

namespace http
{
bool get(const std::string&, std::string&, std::string& err, const char*, long, long*)
{
    err = "no network in tests";
    return false;
}
std::string urlEncode(const std::string& s)  // same as app/http.cpp
{
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s)
    {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
            out += (char)c;
        else
        {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 0xF];
        }
    }
    return out;
}
} // namespace http

static const char* IMG = "https://image.tmdb.org/t/p";

static const char* kTrending = R"J({"page":1,"results":[
 {"backdrop_path":"/bd1.jpg","id":693134,"title":"Дюна: Часть вторая","original_title":"Dune: Part Two",
  "overview":"Пол Атрейдес объединяется с фрименами.","poster_path":"/p1.jpg","media_type":"movie",
  "genre_ids":[878,12],"release_date":"2024-02-27","vote_average":8.143},
 {"id":17419,"name":"Kevin Bacon","media_type":"person","known_for":[{"id":1,"title":"x"}]},
 {"backdrop_path":null,"id":106379,"name":"Фоллаут","original_name":"Fallout","overview":"",
  "poster_path":"/p2.jpg","media_type":"tv","first_air_date":"2024-04-10","vote_average":8.3,
  "origin_country":["US"]}
],"total_pages":500})J";

static const char* kTv = R"J({"adult":false,"backdrop_path":"/bd.jpg",
 "created_by":[{"id":1,"name":"Жора Крыжовников","profile_path":null}],
 "episode_run_time":[52],"first_air_date":"2023-11-09",
 "genres":[{"id":18,"name":"драма"},{"id":80,"name":"криминал"}],
 "id":220102,
 "last_episode_to_air":{"id":9,"name":"Асфальт","episode_number":8},
 "name":"Слово пацана. Кровь на асфальте","number_of_seasons":1,
 "original_name":"Слово пацана. Кровь на асфальте","overview":"Казань, конец 1980-х.",
 "poster_path":"/poster.jpg",
 "seasons":[{"air_date":null,"episode_count":2,"id":5,"name":"Спецматериалы","poster_path":null,"season_number":0},
            {"air_date":"2023-11-09","episode_count":8,"id":6,"name":"Сезон 1","poster_path":"/s1.jpg","season_number":1}],
 "vote_average":8.4,
 "credits":{"cast":[{"name":"Леон Кемстач","character":"Андрей"},{"name":"Рузиль Минекаев","character":"Марат"}],"crew":[]},
 "external_ids":{"imdb_id":"tt29632826","tvdb_id":null}})J";

static const char* kMovie = R"J({"backdrop_path":"/bd.jpg","genres":[{"id":878,"name":"фантастика"}],
 "id":693134,"imdb_id":"tt15239678","original_title":"Dune: Part Two","overview":"…",
 "poster_path":"/p.jpg","release_date":"2024-02-27","runtime":166,"title":"Дюна: Часть вторая",
 "vote_average":8.1,"belongs_to_collection":{"id":726871,"name":"Дюна (Коллекция)"},
 "external_ids":{"imdb_id":"tt15239678"},
 "credits":{"cast":[{"id":1190668,"name":"Тимоти Шаламе","character":"Пол Атрейдес","profile_path":"/tc.jpg"}],
            "crew":[{"id":137427,"name":"Дени Вильнёв","job":"Director","profile_path":"/dv.jpg"}]},
 "recommendations":{"page":1,"results":[
  {"id":438631,"title":"Дюна","original_title":"Dune","media_type":"movie","poster_path":"/r1.jpg",
   "release_date":"2021-09-15","genre_ids":[878,12],"vote_average":7.8},
  {"id":0,"title":"broken"}],"total_pages":2}})J";

static const char* kCombinedCredits = R"J({
  "id": 137427,
  "cast": [
    {"id": 999,"title":"Камео","media_type":"movie","popularity":5.0,"vote_average":6.0,"character":"Self","poster_path":"/c.jpg","release_date":"2010-01-01"}
  ],
  "crew": [
    {"id": 693134,"title":"Дюна: Часть вторая","media_type":"movie","popularity":90.0,"vote_average":8.2,"job":"Director","poster_path":"/d2.jpg","release_date":"2024-02-27"},
    {"id": 438631,"title":"Дюна","media_type":"movie","popularity":80.0,"vote_average":7.9,"job":"Director","poster_path":"/d1.jpg","release_date":"2021-09-15"},
    {"id": 693134,"title":"Дюна: Часть вторая","media_type":"movie","popularity":90.0,"vote_average":8.2,"job":"Writer","poster_path":"/d2.jpg","release_date":"2024-02-27"},
    {"id": 555,"name":"Бегущий по лезвию 2099","media_type":"tv","popularity":70.0,"vote_average":8.0,"job":"Producer","poster_path":"/b.jpg","first_air_date":"2025-01-01"}
  ]
})J";

static const char* kSeason = R"J({"_id":"x","air_date":"2023-11-09","episodes":[
 {"air_date":"2023-11-09","episode_number":1,"name":"Пришиться","overview":"o1","runtime":53,
  "season_number":1,"still_path":"/e1.jpg","crew":[{"name":"Режиссёр"}],"guest_stars":[{"name":"Гость"}]},
 {"air_date":"2023-11-09","episode_number":2,"name":"Отшиться","overview":"","runtime":null,
  "season_number":1,"still_path":null,"crew":[],"guest_stars":[]}
],"name":"Сезон 1","season_number":1})J";

static void test_json_helpers()
{
    std::printf("[1/7] json::topLevel and json::object...\n");
    std::string top = json::topLevel(kTv);
    CHECK(json::str(kTv, "name") == "Жора Крыжовников");      // the naive read
    CHECK(json::str(top, "name") == "Слово пацана. Кровь на асфальте");
    CHECK(json::str(top, "imdb_id").empty());                 // nested only
    CHECK(json::str(json::object(kTv, "external_ids"), "imdb_id") == "tt29632826");
    CHECK(json::object(kTv, "missing").empty());
    // Braces and quotes inside strings are not structure.
    std::string tricky = R"J({"a":"x{\"y\":[1]}","b":{"c":"d"},"e":"f"})J";
    std::string t2 = json::topLevel(tricky);
    CHECK(json::str(t2, "a") == "x{\"y\":[1]}");
    CHECK(json::str(t2, "c").empty());
    CHECK(json::str(t2, "e") == "f");

    // escape(): control characters too, and str() reads it all back.
    std::string raw = std::string("tab\there \"q\" back\\slash\x01 nl\n");
    std::string esc = json::escape(raw);
    CHECK(esc.find('\t') == std::string::npos && esc.find('\x01') == std::string::npos);
    CHECK(json::str("{\"k\":\"" + esc + "\"}", "k") == raw.substr(0, raw.find('\x01')) +
                                                          "\x01 nl\n");
    // A lone surrogate half and \u0000 become U+FFFD, not broken UTF-8 / a NUL.
    CHECK(json::str(R"J({"k":"a\ud800b"})J", "k") == "a\xEF\xBF\xBD" "b");
    CHECK(json::str(R"J({"k":"a\u0000b"})J", "k") == "a\xEF\xBF\xBD" "b");
    CHECK(json::str(R"J({"k":"😀"})J", "k") == "\xF0\x9F\x98\x80");
    // json::strings decodes \uXXXX and escapes just like json::str.
    auto strs = json::strings(R"J({"voices":["\u0414\u0443\u0431\u043b\u044f\u0436","Jaskier \"Pro\""]})J", "voices");
    CHECK(strs.size() == 2 && strs[0] == "Дубляж" && strs[1] == "Jaskier \"Pro\"");
    // A number too long for 64 bits saturates instead of overflowing.
    CHECK(json::integer(R"J({"n":123456789012345678901234567890})J", "n", 0) == LLONG_MAX);
    CHECK(json::integer(R"J({"n":-42})J", "n", 0) == -42);
    std::printf("      PASSED\n");
}

static void test_urls()
{
    std::printf("[2/7] Request URLs, keys, languages, cache keys...\n");
    tmdb::Settings s;
    s.apiKey = "0123456789abcdef0123456789abcdef";
    s.language = tmdb::languageFor("ru");
    CHECK(s.language == "ru-RU");
    CHECK(tmdb::languageFor("xx") == "en-US");
    std::string u = tmdb::requestUrl(s, "/search/multi", { { "query", "Слово пацана" } });
    CHECK(u.rfind("https://api.themoviedb.org/3/search/multi?query=%D0%A1", 0) == 0);
    CHECK(u.find("&language=ru-RU") != std::string::npos);
    CHECK(u.find("&api_key=0123456789abcdef0123456789abcdef") != std::string::npos);

    CHECK(!tmdb::isBearerToken(s.apiKey));
    tmdb::Settings b = s;
    b.apiKey = "eyJhbGciOiJIUzI1NiJ9.eyJhdWQiOiIxMjMifQ.signature";
    CHECK(tmdb::isBearerToken(b.apiKey));
    CHECK(tmdb::requestUrl(b, "/movie/popular").find("api_key") == std::string::npos);

    // The key is not part of the cache key; the rest of the URL is.
    tmdb::Settings other = s;
    other.apiKey = "ffffffffffffffffffffffffffffffff";
    CHECK(tmdb::cacheKey(tmdb::requestUrl(s, "/tv/1")) ==
          tmdb::cacheKey(tmdb::requestUrl(other, "/tv/1")));
    CHECK(tmdb::cacheKey(tmdb::requestUrl(s, "/tv/1")) !=
          tmdb::cacheKey(tmdb::requestUrl(s, "/tv/2")));
    CHECK(tmdb::cacheKey("x").size() == 16);

    // A mirror with a trailing slash.
    tmdb::Settings m = s;
    m.apiBase = "https://mirror.example/3/";
    CHECK(tmdb::requestUrl(m, "/tv/1").rfind("https://mirror.example/3/tv/1?", 0) == 0);

    CHECK(tmdb::imageUrl(IMG, "w185", "/a.jpg") == "https://image.tmdb.org/t/p/w185/a.jpg");
    CHECK(tmdb::imageUrl(IMG, "w185", "").empty());
    CHECK(tmdb::imageUrl(IMG, "w185", "null").empty());
    CHECK(tmdb::rewriteLegacyImageUrl("http://tmdb-img.rootu.top/t/p/w185/abc.jpg", IMG) ==
          "https://image.tmdb.org/t/p/w185/abc.jpg");
    CHECK(tmdb::rewriteLegacyImageUrl("https://tmdb-img.rootu.top/t/p/w342/def.jpg", IMG) ==
          "https://image.tmdb.org/t/p/w342/def.jpg");
    CHECK(tmdb::rewriteLegacyImageUrl("https://example.com/poster.jpg", IMG) ==
          "https://example.com/poster.jpg");

    auto fbRootu = tmdb::imageFallbackUrls("http://tmdb-img.rootu.top/t/p/w185/abc.jpg");
    CHECK(fbRootu.size() == 2);
    CHECK(fbRootu[0] == "https://imagetmdb.cub.black/t/p/w185/abc.jpg");
    CHECK(fbRootu[1] == "https://nx-tmdb-proxy.langegen.workers.dev/t/p/w185/abc.jpg");
    auto fbWorker = tmdb::imageFallbackUrls("https://nx-tmdb-proxy.langegen.workers.dev/t/p/w342/x.jpg");
    CHECK(fbWorker.size() == 2);
    CHECK(fbWorker[0] == "http://tmdb-img.rootu.top/t/p/w342/x.jpg");
    CHECK(fbWorker[1] == "https://imagetmdb.cub.black/t/p/w342/x.jpg");
    CHECK(tmdb::imageFallbackUrls("https://example.com/poster.jpg").empty());
    std::printf("      PASSED\n");
}

static void test_list()
{
    std::printf("[3/7] A trending list: films and series, people skipped...\n");
    auto items = tmdb::parseList(kTrending, IMG, -1);
    CHECK(items.size() == 2);
    CHECK(items[0].kind == content::Kind::Movie);
    CHECK(items[0].tmdbId == 693134);
    CHECK(items[0].title == "Дюна: Часть вторая");
    CHECK(items[0].originalTitle == "Dune: Part Two");
    CHECK(items[0].year == "2024");
    CHECK(items[0].posterUrl == "https://image.tmdb.org/t/p/w185/p1.jpg");
    CHECK(items[0].backdropUrl == "https://image.tmdb.org/t/p/w1280/bd1.jpg");
    CHECK(items[0].rating > 8.1 && items[0].rating < 8.2);
    CHECK(items[0].key() == "tmdb_movie_693134");
    CHECK(items[1].kind == content::Kind::Series);
    CHECK(items[1].title == "Фоллаут");
    CHECK(items[1].backdropUrl.empty());
    CHECK(items[1].key() == "tmdb_tv_106379");
    // A forced kind ignores media_type.
    CHECK(tmdb::parseList(R"J({"results":[{"id":5,"name":"S"}]})J", IMG, 1)[0].isSeries());
    std::printf("      PASSED\n");
}

static void test_details()
{
    std::printf("[4/7] Details: a series (nested names, specials last) and a film...\n");
    content::Details d;
    CHECK(tmdb::parseDetails(kTv, content::Kind::Series, IMG, d));
    CHECK(d.item.title == "Слово пацана. Кровь на асфальте");
    CHECK(d.item.imdbId == "tt29632826");
    CHECK(d.item.seasonCount == 1);
    CHECK(d.item.runtimeMin == 52);
    CHECK(d.item.genres.size() == 2 && d.item.genres[1] == "криминал");
    CHECK(d.seasons.size() == 2);
    CHECK(d.seasons[0].number == 1 && d.seasons[0].episodeCount == 8);
    CHECK(d.seasons[1].number == 0);  // specials moved to the end
    CHECK(d.cast.size() == 2 && d.cast[0].name == "Леон Кемстач");
    CHECK(d.cast[0].role == "Андрей");
    CHECK(d.directors.size() == 1 && d.directors[0].name == "Жора Крыжовников");
    CHECK(d.directors[0].role == "Creator");

    content::Details m;
    CHECK(tmdb::parseDetails(kMovie, content::Kind::Movie, IMG, m));
    CHECK(m.item.title == "Дюна: Часть вторая");   // not the collection's name
    CHECK(m.item.imdbId == "tt15239678");
    CHECK(m.item.runtimeMin == 166);
    CHECK(m.item.posterUrlLarge == "https://image.tmdb.org/t/p/w342/p.jpg");
    CHECK(m.cast.size() == 1 && m.cast[0].name == "Тимоти Шаламе");
    CHECK(m.cast[0].role == "Пол Атрейдес");
    CHECK(m.directors.size() == 1 && m.directors[0].name == "Дени Вильнёв");
    CHECK(m.directors[0].role == "Director");
    // Recommendations: their ids and titles don't leak into the film's own.
    CHECK(m.item.tmdbId == 693134);
    CHECK(m.similar.size() == 1);
    CHECK(m.similar[0].tmdbId == 438631 && m.similar[0].title == "Дюна");
    CHECK(m.similar[0].kind == content::Kind::Movie);
    CHECK(m.similar[0].posterUrl == "https://image.tmdb.org/t/p/w185/r1.jpg");
    CHECK(d.similar.empty());
    CHECK(!tmdb::parseDetails("{}", content::Kind::Movie, IMG, m));
    std::printf("      PASSED\n");
}

static void test_person_credits()
{
    std::printf("[4b/7] Person combined credits (director and actor filtering, popularity sort)...\n");
    auto directed = tmdb::parsePersonCredits(kCombinedCredits, IMG, true);
    CHECK(directed.size() == 2); // 693134 (deduplicated between Director and Writer) and 438631
    CHECK(directed[0].tmdbId == 693134); // popularity 90 > 80
    CHECK(directed[0].title == "Дюна: Часть вторая");
    CHECK(directed[1].tmdbId == 438631);
    CHECK(directed[1].title == "Дюна");

    auto acted = tmdb::parsePersonCredits(kCombinedCredits, IMG, false);
    CHECK(acted.size() == 1);
    CHECK(acted[0].tmdbId == 999);
    CHECK(acted[0].title == "Камео");
    std::printf("      PASSED\n");
}

static void test_season()
{
    std::printf("[5/7] A season's episodes...\n");
    auto eps = tmdb::parseSeason(kSeason, IMG);
    CHECK(eps.size() == 2);
    CHECK(eps[0].title == "Пришиться");      // not the crew's "name"
    CHECK(eps[0].number == 1 && eps[0].season == 1);
    CHECK(eps[0].runtimeMin == 53);
    CHECK(eps[0].stillUrl == "https://image.tmdb.org/t/p/w300/e1.jpg");
    CHECK(eps[1].stillUrl.empty());
    CHECK(eps[1].stremioId("tt29632826") == "tt29632826:1:2");
    CHECK(eps[1].stremioId("").empty());
    std::printf("      PASSED\n");
}

static bool hasParam(const tmdb::ListQuery& q, const std::string& k, const std::string& v)
{
    for (const auto& p : q.params)
        if (p.first == k && p.second == v) return true;
    return false;
}

static void test_queries()
{
    std::printf("[7/7] Discover and search queries, genre ids...\n");
    tmdb::Discover d;
    d.kind     = content::Kind::Series;
    d.genre    = 18;
    d.yearFrom = 2010;
    d.yearTo   = 2019;
    d.sort     = tmdb::Discover::Sort::Rating;
    auto q = tmdb::discoverQuery(d);
    CHECK(q.path == "/discover/tv" && q.kind == 1);
    CHECK(hasParam(q, "with_genres", "18"));
    CHECK(hasParam(q, "first_air_date.gte", "2010-01-01"));
    CHECK(hasParam(q, "first_air_date.lte", "2019-12-31"));
    CHECK(hasParam(q, "sort_by", "vote_average.desc"));
    CHECK(hasParam(q, "vote_count.gte", "300"));

    tmdb::Discover m;  // a film, any genre, newest
    m.sort = tmdb::Discover::Sort::Newest;
    auto mq = tmdb::discoverQuery(m);
    CHECK(mq.path == "/discover/movie" && mq.kind == 0);
    CHECK(hasParam(mq, "sort_by", "primary_release_date.desc"));
    for (const auto& p : mq.params) CHECK(p.first != "with_genres");

    auto s = tmdb::searchQuery("Дюна", 0, 2024);
    CHECK(s.path == "/search/movie" && hasParam(s, "primary_release_year", "2024"));
    auto t = tmdb::searchQuery("Слово пацана", 1, 0);
    CHECK(t.path == "/search/tv");
    for (const auto& p : t.params) CHECK(p.first != "first_air_date_year");
    CHECK(tmdb::searchQuery("x").path == "/search/multi");

    auto items = tmdb::parseList(kTrending, IMG, -1);
    CHECK(items[0].genreIds.size() == 2 && items[0].genreIds[0] == 878);
    CHECK(json::integers(R"J({"a":[ 1, 22 ,333]})J", "a").size() == 3);
    CHECK(tmdb::genres(content::Kind::Movie).size() > 10);
    std::printf("      PASSED\n");
}

static void test_errors()
{
    std::printf("[6/7] TMDB error bodies...\n");
    CHECK(tmdb::errorMessage(R"J({"success":false,"status_code":7,"status_message":"Invalid API key: You must be granted a valid key."})J")
              .rfind("Invalid API key", 0) == 0);
    CHECK(tmdb::errorMessage(kMovie).empty());
    CHECK(tmdb::errorMessage(R"J({"success":false})J") == "TMDB error");
    std::printf("      PASSED\n");
}

static const char* kMovieWithTranslations = R"J({
  "id": 1384528,
  "title": "\u0B93.\u0BAE\u0BCD: Operation Mole",
  "original_title": "\u0B93.\u0BAE\u0BCD: Operation Mole",
  "original_language": "ta",
  "overview": "",
  "release_date": "2026-11-19",
  "runtime": 178,
  "vote_average": 0.0,
  "translations": {
    "translations": [
      {
        "iso_3166_1": "US",
        "iso_639_1": "en",
        "data": {
          "title": "O.M: Operation Mole",
          "overview": "An elite undercover operative infiltrates a syndicate."
        }
      }
    ]
  }
})J";

static const char* kTamilList = R"J({
  "page": 1,
  "results": [
    {
      "id": 1384528,
      "title": "\u0B93.\u0BAE\u0BCD: Operation Mole",
      "original_title": "\u0B93.\u0BAE\u0BCD: Operation Mole",
      "original_language": "ta"
    },
    {
      "id": 1310458,
      "title": "\u0B9A\u0BBE\u0BAF\u0BBE\u0BB5\u0BA9\u0BAPropagation",
      "original_title": "\u0B9A\u0BBE\u0BAF\u0BBE\u0BB5\u0BA9\u0BAE\u0BCD",
      "original_language": "ta"
    }
  ],
  "total_pages": 1
})J";

static void test_renderability()
{
    std::printf("[8/8] Unsupported glyph detection, sanitization and English translation fallback...\n");

    // Latin, Cyrillic, CJK
    CHECK(!tmdb::hasUnsupportedGlyphs("Spider-Man: No Way Home"));
    CHECK(!tmdb::hasUnsupportedGlyphs("Человек-паук: Нет пути домой"));
    CHECK(!tmdb::hasUnsupportedGlyphs("ゴジラ-0.0"));
    CHECK(!tmdb::hasUnsupportedGlyphs("호프"));
    CHECK(!tmdb::hasUnsupportedGlyphs("007: Казино Рояль"));

    // Indic, Thai, Arabic
    CHECK(tmdb::hasUnsupportedGlyphs("\xD0\x9E" /* О in Cyrillic */) == false);
    CHECK(tmdb::hasUnsupportedGlyphs("\xE0\xAE\x93.\xE0\xAE\xAE\xE0\xAF\x8D: Operation Mole")); // Tamil: ஓ.ம்: Operation Mole
    CHECK(tmdb::hasUnsupportedGlyphs("\xE0\xA4\xB0\xE0\xA4\xBE\xE0\xA4\xAE")); // Hindi: राम
    CHECK(tmdb::hasUnsupportedGlyphs("\xE0\xB0\xB0\xE0\xB0\xA3")); // Telugu: రణ
    CHECK(tmdb::hasUnsupportedGlyphs("\xD8\xA3\xD9\x88\xD8\xB3\xD9\x83\xD8\xA7\xD8\xB1")); // Arabic: أوسكار
    CHECK(tmdb::hasUnsupportedGlyphs("\xE0\xB8\xA0\xE0\xB8\xB2\xE0\xB8\x9E")); // Thai: ภาพ

    // Sanitization
    CHECK(tmdb::sanitizeRenderable("\xE0\xAE\x93.\xE0\xAE\xAE\xE0\xAF\x8D: Operation Mole") == "Operation Mole");
    CHECK(tmdb::sanitizeRenderable("\xE0\xAE\x9A\xE0\xAE\xBE\xE0\xAE\xAF\xE0\xAE\xBE") == "");
    CHECK(tmdb::sanitizeRenderable("  -.: Operation Mole :.-  ") == "Operation Mole");
    CHECK(tmdb::sanitizeRenderable("Dune: Part Two") == "Dune: Part Two");
    CHECK(tmdb::sanitizeRenderable("Дюна: Часть вторая") == "Дюна: Часть вторая");

    // Details parsing with translations
    content::Details d;
    CHECK(tmdb::parseDetails(kMovieWithTranslations, content::Kind::Movie, IMG, d));
    CHECK(d.item.title == "O.M: Operation Mole");
    CHECK(d.item.englishTitle == "O.M: Operation Mole");
    CHECK(d.item.overview == "An elite undercover operative infiltrates a syndicate.");

    // English translation is also preserved when primary title is valid Russian.
    const char* kAnimeRuWithEn = R"J({
      "id": 127532,
      "name": "Поднятие уровня в одиночку",
      "original_name": "俺だけレベルアップな件",
      "original_language": "ja",
      "translations": {"translations": [{"iso_639_1": "en", "data": {"name": "Solo Leveling"}}]}
    })J";
    content::Details ani;
    CHECK(tmdb::parseDetails(kAnimeRuWithEn, content::Kind::Series, IMG, ani));
    CHECK(ani.item.title == "Поднятие уровня в одиночку");
    CHECK(ani.item.englishTitle == "Solo Leveling");

    // List parsing sanitizes titles with mixed unsupported glyphs
    auto list = tmdb::parseList(kTamilList, IMG, 0);
    CHECK(list.size() == 2);
    CHECK(list[0].title == "Operation Mole"); // Cleaned from "ஓ.ம்: Operation Mole"

    std::printf("      PASSED\n");
}

static void test_episode_air_dates()
{
    std::printf("[9/9] Episode air dates, next_episode_to_air, localized formatting...\n");
    const char* kReturningTv = R"J({
      "id": 99999,
      "name": "Тестовый сериал",
      "status": "Returning Series",
      "number_of_seasons": 2,
      "next_episode_to_air": {
        "season_number": 2,
        "episode_number": 5,
        "air_date": "2026-12-19",
        "name": "Финал полусезона"
      },
      "seasons": [
        {"season_number": 1, "episode_count": 8, "air_date": "2024-05-01", "name": "Сезон 1"},
        {"season_number": 2, "episode_count": 8, "air_date": "2026-11-21", "name": "Сезон 2"}
      ]
    })J";
    content::Details d;
    CHECK(tmdb::parseDetails(kReturningTv, content::Kind::Series, IMG, d));
    CHECK(d.item.seriesStatus == "Returning Series");
    CHECK(d.item.nextEpSeason == 2 && d.item.nextEpNumber == 5);
    CHECK(d.item.nextEpAirDate == "2026-12-19");
    CHECK(d.item.nextEpName == "Финал полусезона");

    CHECK(content::formatAirDate("2026-12-19", "ru") == "19 дек 2026");
    CHECK(content::formatAirDate("2026-05-03", "ru") == "3 мая 2026");
    CHECK(content::formatAirDate("2026-12-19", "uk") == "19 гру 2026");
    CHECK(content::formatAirDate("2026-12-19", "en") == "Dec 19, 2026");
    CHECK(content::formatAirDate("2026-12-19", "fr") == "19 déc. 2026");
    CHECK(content::formatAirDate("2026-12-19T20:00:00.000Z", "ru") == "19 дек 2026");
    CHECK(content::formatAirDate("2024", "ru") == "2024");
    CHECK(content::formatAirDate("", "ru").empty());

    CHECK(content::isFutureAirDate("2026-12-19", 20261212) == true);
    CHECK(content::isFutureAirDate("2026-12-12", 20261212) == false);
    CHECK(content::isFutureAirDate("2026-12-11", 20261212) == false);
    CHECK(content::isFutureAirDate("bad", 20261212) == false);
    std::printf("      PASSED\n");
}

static void test_kinopoisk()
{
    std::printf("[10/10] Kinopoisk client: URLs, lists, anime, details, seasons, staff, errors...\n");

    auto liveGenres = kinopoisk::parseFiltersGenres(R"J({"genres":[{"id":2,"genre":"Драма"},{"id":24,"genre":"Аниме"},{"id":13,"genre":"Комедия"}]})J");
    CHECK(liveGenres.size() == 3);
    CHECK(kinopoisk::tmdbGenreToKp(18, liveGenres) == 2);
    CHECK(kinopoisk::tmdbGenreToKp(-16, liveGenres) == 24);
    CHECK(kinopoisk::tmdbGenreToKp(28, liveGenres) == 11);  // fallback static map

    const std::string base = "https://kinopoiskapiunofficial.tech";
    CHECK(kinopoisk::listUrl(base, tmdb::ListQuery{ "/trending/all/week", {}, -1 }, 2, liveGenres) ==
          "https://kinopoiskapiunofficial.tech/api/v2.2/films/collections?type=TOP_POPULAR_ALL&page=2");
    CHECK(kinopoisk::listUrl(base, tmdb::ListQuery{ "/movie/top_rated", {}, 0 }, 1, liveGenres) ==
          "https://kinopoiskapiunofficial.tech/api/v2.2/films/collections?type=TOP_250_MOVIES&page=1");
    CHECK(kinopoisk::listUrl(base, tmdb::searchQuery("Матрица", 0, 1999), 1, liveGenres).find("keyword=%D0%9C") != std::string::npos);
    CHECK(kinopoisk::listUrl(base, tmdb::searchQuery("Матрица", 0, 1999), 1, liveGenres).find("&type=FILM&order=NUM_VOTE&yearFrom=1999&yearTo=1999&page=1") != std::string::npos);

    tmdb::Discover ad;
    ad.kind = content::Kind::Series;
    ad.anime = true;
    ad.yearFrom = 2020;
    ad.yearTo = 2025;
    ad.sort = tmdb::Discover::Sort::Rating;
    CHECK(kinopoisk::listUrl(base, tmdb::discoverQuery(ad), 3, liveGenres) ==
          "https://kinopoiskapiunofficial.tech/api/v2.2/films?type=TV_SERIES&genres=24&yearFrom=2020&yearTo=2025&order=RATING&page=3");

    const char* kKpList = R"J({"total":2,"totalPages":5,"items":[
      {"kinopoiskId":301,"imdbId":"tt0133093","nameRu":"Матрица","nameOriginal":"The Matrix","year":1999,"ratingKinopoisk":8.5,"type":"FILM",
       "posterUrl":"https://kp/301.jpg","posterUrlPreview":"https://kp/small/301.jpg","coverUrl":"https://kp/cover/301.jpg",
       "genres":[{"genre":"фантастика"},{"genre":"боевик"}],"countries":[{"country":"США"}]},
      {"kinopoiskId":456,"nameRu":"Атака титанов","nameOriginal":"Shingeki no Kyojin","year":2013,"ratingImdb":9.1,"type":"TV_SERIES",
       "posterUrl":"https://kp/456.jpg","genres":[{"genre":"аниме"}],"countries":[{"country":"Япония"}]}
    ]})J";
    int tp = 0;
    auto items = kinopoisk::parseList(kKpList, -1, tp);
    CHECK(tp == 5 && items.size() == 2);
    CHECK(items[0].kpId == 301 && content::isKpSyntheticId(items[0].tmdbId));
    CHECK(content::kpIdFromSynthetic(items[0].tmdbId) == 301);
    CHECK(items[0].key() == "kp_movie_301" && items[0].imdbId == "tt0133093");
    CHECK(items[0].posterUrl == "https://kp/small/301.jpg" && items[0].posterUrlLarge == "https://kp/301.jpg");
    CHECK(items[0].backdropUrl == "https://kp/cover/301.jpg");
    CHECK(items[0].rating > 8.4 && items[0].rating < 8.6);
    CHECK(!tmdb::isAnime(items[0]));
    CHECK(items[1].isSeries() && items[1].key() == "kp_tv_456");
    CHECK(tmdb::isAnime(items[1]));

    const char* kKpFilm = R"J({"kinopoiskId":777,"imdbId":"tt0903747","nameRu":"Во все тяжкие","nameOriginal":"Breaking Bad",
      "year":2008,"filmLength":47,"ratingKinopoisk":8.9,"type":"TV_SERIES","serial":true,"completed":true,
      "description":"Учитель химии...","posterUrl":"https://kp/777.jpg","posterUrlPreview":"https://kp/s/777.jpg",
      "genres":[{"genre":"криминал"},{"genre":"драма"}]})J";
    const char* kKpStaff = R"J([
      {"staffId":10,"nameRu":"Винс Гиллиган","professionKey":"DIRECTOR","posterUrl":"https://kp/p/10.jpg"},
      {"staffId":20,"nameRu":"Брайан Крэнстон","description":"Уолтер Уайт","professionKey":"ACTOR","posterUrl":"https://kp/p/20.jpg"}
    ])J";
    const char* kKpSim = R"J({"total":1,"items":[{"kinopoiskId":888,"nameRu":"Лучше звоните Солу","posterUrlPreview":"https://kp/s/888.jpg"}]})J";
    const char* kKpSeasons = R"J({"total":1,"items":[{"number":1,"episodes":[
      {"seasonNumber":1,"episodeNumber":1,"nameRu":"Пилот","nameEn":"Pilot","synopsis":"S","releaseDate":"2008-01-20"}
    ]}]})J";
    content::Details d;
    CHECK(kinopoisk::parseDetails(kKpFilm, kKpStaff, kKpSim, kKpSeasons, content::Kind::Series, d));
    CHECK(d.item.kpId == 777 && d.item.seriesStatus == "Ended" && d.item.seasonCount == 1);
    CHECK(d.directors.size() == 1 && d.directors[0].key() == "kp_person_10");
    CHECK(d.cast.size() == 1 && d.cast[0].name == "Брайан Крэнстон" && d.cast[0].role == "Уолтер Уайт");
    CHECK(d.similar.size() == 1 && d.similar[0].kpId == 888 && d.similar[0].isSeries());

    auto eps = kinopoisk::parseSeason(kKpSeasons, 1);
    CHECK(eps.size() == 1 && eps[0].title == "Пилот" && eps[0].airDate == "2008-01-20");
    CHECK(eps[0].stremioId(d.item.imdbId) == "tt0903747:1:1");

    const char* kKpPerson = R"J({"personId":20,"films":[
      {"filmId":777,"nameRu":"Во все тяжкие","rating":"8.9","professionKey":"ACTOR"},
      {"filmId":999,"nameRu":"Анонс","rating":"95%","professionKey":"ACTOR"},
      {"filmId":777,"nameRu":"Во все тяжкие","rating":"8.9","professionKey":"ACTOR"},
      {"filmId":500,"nameRu":"Продюсерский","rating":"7.1","professionKey":"PRODUCER"}
    ]})J";
    auto acted = kinopoisk::parsePersonCredits(kKpPerson, false);
    CHECK(acted.size() == 2 && acted[0].kpId == 777 && acted[1].rating == 0.0);
    auto directed = kinopoisk::parsePersonCredits(kKpPerson, true);
    CHECK(directed.size() == 1 && directed[0].kpId == 500);

    CHECK(kinopoisk::errorMessage("", 401).find("invalid API key") != std::string::npos);
    CHECK(kinopoisk::errorMessage("", 402).find("limit") != std::string::npos);
    CHECK(kinopoisk::errorMessage(R"J({"message":"Oops"})J", 500) == "Kinopoisk: Oops");
    std::printf("      PASSED\n");
}

int main()
{
    std::printf("=========================================\n");
    std::printf(" NX TORRENT PLAYER: TMDB CLIENT          \n");
    std::printf("=========================================\n\n");
    test_json_helpers();
    test_urls();
    test_list();
    test_details();
    test_person_credits();
    test_season();
    test_errors();
    test_queries();
    test_renderability();
    test_episode_air_dates();
    test_kinopoisk();
    std::printf("\nALL TESTS PASSED\n");
    return 0;
}
