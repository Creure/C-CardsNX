#pragma once
#include <nlohmann/json.hpp>

#include <algorithm>
#include <map>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace cards {

struct CustomPage {
    std::string name;
    std::vector<std::string> titles;
};

// A folder in the grid view: some of a page's cards together (their ids, 16 hex digits).
// Settings > Customisation > Show on HOME: the parts that can be turned off.
enum HidePart { kHideDiscord = 1, kHideSort = 2, kHideBell = 4, kHideMusic = 8, kHidePower = 16, kHideGrid = 32 };

struct GridFolder {
    std::string name;
    int page = 0;
    std::vector<std::string> titles;
};

// Writes `data` to `path` on CardsNX's writer thread (Library.cpp): the
// screen's thread never waits on the SD card, which an install or the
// pictures can keep busy for seconds. The newest data for a path wins.
void writeLater(const std::string& path, std::string data);
void flushWrites(); // everything written (before HOME closes)

// CardsNX's settings (the gear, or the Nintendo page > Settings), in
// sdmc:/config/CardsNX/settings.json.
struct Settings {
    static constexpr int kBuiltinPages = 4;
    static constexpr int kMaxCustomPages = 8;
    static constexpr int kMaxPages = kBuiltinPages + kMaxCustomPages;
    std::vector<CustomPage> customPages;
    std::vector<GridFolder> folders; // the grid view's folders
    int gridCard = 0; // a card that opens the grid view: 0 none, 1 at the front, 2 at the back
    bool lite = false;   // Settings > Customisation > Lite mode: fewer animations and effects
    int gameStyle = 0;   // Settings > Customisation > Game style: 0 off, 1 Mario Kart, 2 Splatoon, 3 Persona 5, 4 Zelda
    int liteSaved = 3;   // (Animations and Moving background as they were: 1, 2; back when it's off)
    int hide = 0;        // Settings > Customisation > Show on HOME: the parts turned off (HidePart bits)
    struct PictureFit { float zoom = 1.f, x = 0.f, y = 0.f; };
    std::map<std::string, PictureFit> fits; // + > Pictures > Fit: "card:<id>" / "bg:<id>"
    bool notificationCards = true;
    bool lockGameBanner = true; // the playing game's background behind the lock screen's clock
    bool lockGameTitle = true;  // its title picture (or name) on the lock screen
    bool music = true;
    int musicVolume = 60;     // 0..100
    bool shuffle = false;
    bool repeat = false;      // the same song again
    bool musicInGames = true; // YouTube Music keeps playing when a game starts (Settings > Sound)
    bool sounds = true;
    int soundVolume = 80;     // 0..100
    bool players = true;      // Nextendo's green dots
    bool motion = true;       // animations (off: things move straight to place)
    bool bgMotion = true;     // the background art drifts
    int startPage = 0;        // (old: the page order's first is where it opens now)
    std::vector<int> pageOrder = {0, 1, 2, 3}; // the pages in order: 0 games, 1 homebrew, 2 Nintendo, 3 media, then custom pages
    int lastPage = -1; // the custom page something was started from: back there afterwards
    int sort = 1;             // 0 last played, 1 title, 2 most played, 3 my order (Plus > Move)
    int haze = 45;            // how much the background art is softened, 0..80
    bool boxArt = true;       // box covers on cards (off: the eShop banner)
    int accent = 0;           // the focus colour (see kAccents)
    int glass = 1;            // 0 clear, 1 frosted, 2 dark
    int layout = 0;           // 0 the row, 1 Halo: the chosen game in the middle (Settings > Look > Layout)
    int style = 0;            // 0 the glass look, 1 Material 3, 2 Soft, 3 Snow, 4 SmokeNX, 5 2OS (Settings > Look > Style)
    int gameCardDisplay = 0;
    int gameCardIcons = 0;
    bool showInsertedGameCardIcon() const { return gameCardIcons >= 1; }
    bool showRequiredGameCardIcon() const { return gameCardIcons == 2; }
    int launchStyle = 0;      // starting a game: 0 simple fade, 1 splash, 2 card zoom, 3 card flip, 4 dive in, 5 off
    bool clock24 = true;
    bool twoLight = false;    // 2OS: the white look (Settings > Customisation > 2OS look)
    bool showFree = true;     // free space in the status pill
    bool showTemp = true;     // the chip's temperature in the status pill (red and said when hot)
    bool titlePics = true;    // a 3D picture by the game's name in the panel
    // Homebrew moved by hand (+ > Move to Media / Move to Homebrew): .nro paths,
    // NRO forwarders' title IDs. Out: the ones Media takes by itself, kept out.
    std::vector<std::string> mediaIn, mediaOut;
    std::vector<std::string> gamesIn, gamesOut; // moved by hand onto / off the Games page (ports, ...)
    std::vector<std::string> fullCards;         // homebrew drawn as games' cards (+ > Show as a full card)
    std::uint64_t nroHash = 0;  // the .nro files at the last full read (homebrewHash)
    int titles = -1;            // the installed titles then (installedTitleCount)
    bool askUser = false;       // starting a game asks who's playing, as Nintendo's HOME does
    std::string panelApp = "news"; // the panel's right button: "news", "" nothing, else a card's id (hex)
    bool lockScreen = false;    // a lock screen when the console wakes
    bool lockMusic = false;     // the menu's music keeps playing on the lock screen
    bool keepHomebrew = true;   // HOME leaves a homebrew app open to resume, as a game (off: HOME closes it)
    std::string hbPath, hbHost; // the homebrew app left open and the game it runs as (HOME only)
    std::map<std::string, std::string> hiddenCards; // cards hidden with + (their ids and names): still installed
    int sheetBack = -1, sheetBackRow = 0; // Settings' tab and row while one of Nintendo's screens is open (HOME only)
    std::vector<int> hiddenPages; // pages not shown (ZL / ZR skip them; one always stays)
    bool switube = false;       // SD background player instead of HOME music (legacy settings key)
    bool spotify = false;       // the music player is the Spotify remote (what plays on your phone)
    int deckPlay = -1;          // SmokeNX, A on a game: -1 not asked yet, 0 straight in, 1 its page first
    long long picturesAt = 0;   // when every game's pictures were last made sure of (seconds)
    long long achSeenAt = 0;    // the newest achievement HOME has said (seconds; 0: none said yet)
    bool introDone = false;     // the first-time intro was shown
    std::string wallpaper;      // one picture behind everything ("" = each game's art)
    std::map<std::string, std::string> names; // + > Rename: by title ID (hex) or .nro path
    std::vector<std::string> sheetOrder; // Settings' tabs by name, in his order (new ones after)
    std::string user;         // who games start as (hex), "" = the last one who played
    std::string lastGame;     // the last game (or app) started from here, hex
    long long listsAt = 0;    // when the games and apps were last read in full (seconds since 1970)
    bool perfLog = false;      // sdmc:/config/CardsNX/perf.log: start-up times and slow frames
    std::string language;     // "es", "ja", ... ("" = the console's)
    std::vector<std::string> order[kMaxPages]; // My order, per page: ids (hex)

    void normalizePages() {
        if (customPages.size() > kMaxCustomPages) customPages.resize(kMaxCustomPages);
        const int count = kBuiltinPages + static_cast<int>(customPages.size());
        std::vector<int> valid;
        for (int page : pageOrder)
            if (page >= 0 && page < count && std::find(valid.begin(), valid.end(), page) == valid.end()) valid.push_back(page);
        for (int page = 0; page < count; ++page)
            if (std::find(valid.begin(), valid.end(), page) == valid.end()) valid.push_back(page);
        pageOrder = std::move(valid);
        hiddenPages.erase(std::remove_if(hiddenPages.begin(), hiddenPages.end(), [count](int page) {
            return page < 0 || page >= count;
        }), hiddenPages.end());
        std::sort(hiddenPages.begin(), hiddenPages.end());
        hiddenPages.erase(std::unique(hiddenPages.begin(), hiddenPages.end()), hiddenPages.end());
        if (static_cast<int>(hiddenPages.size()) == count) hiddenPages.erase(hiddenPages.begin());
    }

    static constexpr const char* kPath = "sdmc:/config/CardsNX/settings.json";

    bool pinGameCard() const { return (gameCardDisplay & 1) != 0; }
    bool showGameCardTitle() const { return (gameCardDisplay & 2) != 0; }

    void load() {
        try {
            std::ifstream in(kPath);
            if (!in) return;
            const auto j = nlohmann::json::parse(in);
            music = j.value("music", music);
            musicVolume = j.value("musicVolume", musicVolume);
            shuffle = j.value("shuffle", shuffle);
            repeat = j.value("repeat", repeat);
            musicInGames = j.value("musicInGames", musicInGames);
            sounds = j.value("sounds", sounds);
            soundVolume = j.value("soundVolume", soundVolume);
            players = j.value("players", players);
            motion = j.value("motion", motion);
            bgMotion = j.value("bgMotion", bgMotion);
            startPage = j.value("startPage", startPage);
            pageOrder = j.value("pageOrder", pageOrder);
            customPages.clear();
            if (j.contains("customPages") && j["customPages"].is_array())
                for (const auto& page : j["customPages"]) {
                    if (!page.is_object() || !page.contains("name") || !page["name"].is_string()) continue;
                    CustomPage custom;
                    custom.name = page["name"].get<std::string>();
                    if (custom.name.empty()) continue;
                    if (page.contains("titles") && page["titles"].is_array())
                        for (const auto& id : page["titles"])
                            if (id.is_string() && std::find(custom.titles.begin(), custom.titles.end(), id.get<std::string>()) == custom.titles.end())
                                custom.titles.push_back(id.get<std::string>());
                    customPages.push_back(std::move(custom));
                    if (customPages.size() == kMaxCustomPages) break;
                }
            gridCard = j.value("gridCard", gridCard);
            lite = j.value("lite", lite);
            gameStyle = std::clamp(j.value("gameStyle", gameStyle), 0, 4);
            liteSaved = j.value("liteSaved", liteSaved);
            hide = j.value("hide", hide);
            fits.clear();
            if (j.contains("fits") && j["fits"].is_object())
                for (const auto& [key, v] : j["fits"].items())
                    if (v.is_array() && v.size() == 3 && v[0].is_number() && v[1].is_number() && v[2].is_number())
                        fits[key] = {std::clamp(v[0].get<float>(), 1.f, 4.f), std::clamp(v[1].get<float>(), -.5f, .5f),
                                     std::clamp(v[2].get<float>(), -.5f, .5f)};
            folders.clear();
            if (j.contains("folders") && j["folders"].is_array())
                for (const auto& f : j["folders"]) {
                    if (!f.is_object() || !f.contains("name") || !f["name"].is_string()) continue;
                    GridFolder folder;
                    folder.name = f["name"].get<std::string>();
                    folder.page = f.value("page", 0);
                    if (f.contains("titles") && f["titles"].is_array())
                        for (const auto& id : f["titles"])
                            if (id.is_string()) folder.titles.push_back(id.get<std::string>());
                    if (!folder.name.empty() && folders.size() < 64) folders.push_back(std::move(folder));
                }
            notificationCards = j.value("notificationCards", notificationCards);
            lastPage = j.value("lastPage", lastPage);
            lockGameBanner = j.value("lockGameBanner", lockGameBanner);
            lockGameTitle = j.value("lockGameTitle", lockGameTitle);
            sort = j.value("sortOrder", sort);
            haze = j.value("haze", haze);
            boxArt = j.value("boxArt", boxArt);
            accent = j.value("accent", accent);
            glass = j.value("glass", glass);
            style = std::clamp(j.value("style", style), 0, 5); // (4: SteamOS, 5: 2OS)
            layout = std::clamp(j.value("layout", layout), 0, 1);
            gameCardDisplay = std::clamp(j.value("gameCardDisplay", gameCardDisplay), 0, 3);
            gameCardIcons = std::clamp(j.value("gameCardIcons", gameCardIcons), 0, 2);
            launchStyle = j.value("launchStyle", launchStyle);
            clock24 = j.value("clock24", clock24);
            twoLight = j.value("twoLight", twoLight);
            showFree = j.value("showFree", showFree);
            showTemp = j.value("showTemp", showTemp);
            titlePics = j.value("titlePics", titlePics);
            mediaIn = j.value("mediaIn", mediaIn);
            mediaOut = j.value("mediaOut", mediaOut);
            gamesIn = j.value("gamesIn", gamesIn);
            gamesOut = j.value("gamesOut", gamesOut);
            fullCards = j.value("fullCards", fullCards);
            nroHash = j.value("nroHash", nroHash);
            titles = j.value("titles", titles);
            askUser = j.value("askUser", askUser);
            panelApp = j.value("panelApp", panelApp);
            lockScreen = j.value("lockScreen", lockScreen);
            lockMusic = j.value("lockMusic", lockMusic);
            keepHomebrew = j.value("keepHomebrew", keepHomebrew);
            hbPath = j.value("hbPath", hbPath);
            hbHost = j.value("hbHost", hbHost);
            hiddenCards = j.value("hiddenCards", hiddenCards);
            sheetBack = j.value("sheetBack", sheetBack);
            sheetBackRow = j.value("sheetBackRow", sheetBackRow);
            hiddenPages = j.value("hiddenPages", hiddenPages);
            switube = j.value("switube", switube);
            spotify = j.value("spotify", spotify);
            deckPlay = j.value("deckPlay", deckPlay);
            picturesAt = j.value("picturesAt", picturesAt);
            achSeenAt = j.value("achSeenAt", achSeenAt);
            introDone = j.value("intro2", introDone); // (the new intro: everyone sees it once)
            wallpaper = j.value("wallpaper", wallpaper);
            names = j.value("names", names);
            sheetOrder = j.value("sheetOrder", sheetOrder);
            user = j.value("user", user);
            lastGame = j.value("lastGame", lastGame);
            listsAt = j.value("listsAt", listsAt);
            perfLog = j.value("perfLog", perfLog);
            language = j.value("language", language);
            const char* const keys[4] = {"orderGames", "orderHomebrew", "orderNintendo", "orderMedia"};
            for (int p = 0; p < 4; ++p) order[p] = j.value(keys[p], order[p]);
        } catch (...) {
        }
        normalizePages();
    }

    void save() const {
        nlohmann::json j = {{"music", music}, {"musicVolume", musicVolume}, {"shuffle", shuffle}, {"repeat", repeat}, {"musicInGames", musicInGames},
                            {"sounds", sounds}, {"soundVolume", soundVolume}, {"players", players},
                            {"motion", motion}, {"bgMotion", bgMotion}, {"startPage", startPage}, {"pageOrder", pageOrder},
                            {"sortOrder", sort}, {"haze", haze}, {"boxArt", boxArt}, {"accent", accent},
                            {"glass", glass}, {"style", style}, {"layout", layout}, {"launchStyle", launchStyle}, {"clock24", clock24}, {"twoLight", twoLight}, {"showFree", showFree}, {"showTemp", showTemp}, {"titlePics", titlePics}, {"mediaIn", mediaIn}, {"mediaOut", mediaOut}, {"gamesIn", gamesIn}, {"gamesOut", gamesOut}, {"fullCards", fullCards}, {"nroHash", nroHash}, {"titles", titles}, {"askUser", askUser}, {"panelApp", panelApp},
                            {"lockScreen", lockScreen}, {"lockMusic", lockMusic}, {"keepHomebrew", keepHomebrew}, {"hbPath", hbPath}, {"hbHost", hbHost}, {"hiddenCards", hiddenCards}, {"sheetBack", sheetBack}, {"sheetBackRow", sheetBackRow}, {"hiddenPages", hiddenPages}, {"switube", switube}, {"spotify", spotify}, {"deckPlay", deckPlay}, {"picturesAt", picturesAt}, {"achSeenAt", achSeenAt},{"intro2", introDone}, {"wallpaper", wallpaper}, {"names", names},
                            {"sheetOrder", sheetOrder}, {"user", user}, {"lastGame", lastGame}, {"listsAt", listsAt}, {"perfLog", perfLog}, {"language", language},
                            {"orderGames", order[0]}, {"orderHomebrew", order[1]}, {"orderNintendo", order[2]},
                            {"orderMedia", order[3]}};
        j["customPages"] = nlohmann::json::array();
        for (const auto& page : customPages) j["customPages"].push_back({{"name", page.name}, {"titles", page.titles}});
        j["gridCard"] = gridCard;
        j["lite"] = lite;
        j["gameStyle"] = gameStyle;
        j["liteSaved"] = liteSaved;
        j["hide"] = hide;
        j["fits"] = nlohmann::json::object();
        for (const auto& [key, f] : fits) j["fits"][key] = {f.zoom, f.x, f.y};
        j["folders"] = nlohmann::json::array();
        for (const auto& f : folders) j["folders"].push_back({{"name", f.name}, {"page", f.page}, {"titles", f.titles}});
        j["notificationCards"] = notificationCards;
        j["lastPage"] = lastPage;
        j["lockGameBanner"] = lockGameBanner;
        j["lockGameTitle"] = lockGameTitle;
        j["gameCardDisplay"] = gameCardDisplay;
        j["gameCardIcons"] = gameCardIcons;
        writeLater(kPath, j.dump(2));
    }
};

} // namespace cards
