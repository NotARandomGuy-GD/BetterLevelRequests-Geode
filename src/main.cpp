#include <Geode/Geode.hpp>
#include <Geode/modify/LevelBrowserLayer.hpp>
#include <Geode/modify/LevelCell.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/utils/web.hpp>

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <functional>
#include <iomanip>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

using namespace geode::prelude;

// ============================================================
// Constants & shared state
// ============================================================

namespace {
constexpr char API_BASE[] = "https://gdlvlreq.pages.dev/api";
constexpr char REQUESTS_SEARCH_QUERY[] = "better-level-requests-inbox";
constexpr int DELETE_BUTTON_TAG = 193704;
constexpr int REFRESH_BUTTON_TAG = 193705;
constexpr unsigned int REQUESTS_PER_PAGE = 10;
constexpr float REQUESTS_REFRESH_SECONDS = 30.f;

struct LevelRequest {
    int id;
    std::string levelId;
    std::string name;
    std::int64_t createdAt;
};

LevelBrowserLayer* g_requestBrowser = nullptr;
std::string g_requestUsername;
bool g_requestLoading = false;
bool g_requestDeleting = false;
int g_unresolvedRequestCount = 0;
std::unordered_map<GJGameLevel*, LevelRequest> g_requestsByLevel;
std::vector<LevelRequest> g_pendingRequests;
std::size_t g_nextRequest = 0;
unsigned int g_requestPage = 0;
std::string g_currentLevelSearchKey;
CCArray* g_resolvedLevels = nullptr;

std::string encodeURIComponent(std::string const& value) {
    std::ostringstream encoded;
    encoded << std::uppercase << std::hex;
    for (unsigned char ch : value) {
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9') ||
            ch == '-' || ch == '_' || ch == '.' || ch == '~') {
            encoded << ch;
        } else {
            encoded << '%' << std::setw(2) << std::setfill('0') << static_cast<int>(ch);
        }
    }
    return encoded.str();
}

bool parseLevelId(std::string const& value, int& out) {
    auto r = std::from_chars(value.data(), value.data() + value.size(), out);
    return r.ec == std::errc{} && r.ptr == value.data() + value.size() && out > 0;
}

bool isRequestLevel(GJGameLevel* level) {
    return g_requestsByLevel.find(level) != g_requestsByLevel.end();
}

void showRequestError(std::string const& msg) {
    FLAlertLayer::create("Level Requests", msg, "OK")->show();
}
} // namespace

// ============================================================
// Callback for delete confirmation popup
// ============================================================
namespace {
    std::function<void(int)> g_deleteRequestCallback;
}

// ============================================================
// LevelBrowserLayer hook
// ============================================================
class $modify(LevelRequestsBrowserLayer, LevelBrowserLayer) {

    // --------------------------------------------------------
    // init — first entry into the request browser
    // --------------------------------------------------------
    bool init(GJSearchObject* search) {
        bool isReq = search && search->m_searchQuery == REQUESTS_SEARCH_QUERY;
        if (!isReq) return LevelBrowserLayer::init(search);

        auto acct = GJAccountManager::sharedState();
        if (!acct || acct->m_accountID == 0 || acct->m_username.empty()) return false;

        g_requestBrowser      = this;
        g_requestUsername     = acct->m_username;
        g_requestLoading      = false;
        g_requestDeleting     = false;
        g_unresolvedRequestCount = 0;
        g_requestsByLevel.clear();
        g_pendingRequests.clear();
        g_nextRequest         = 0;
        g_requestPage         = 0;
        g_currentLevelSearchKey.clear();
        if (g_resolvedLevels) { g_resolvedLevels->release(); g_resolvedLevels = nullptr; }
        g_deleteRequestCallback = [this](int id) { this->deleteRequest(id); };

        if (!LevelBrowserLayer::init(search)) {
            g_requestBrowser = nullptr;
            g_requestUsername.clear();
            return false;
        }

        if (m_leftArrow)  { m_leftArrow->setTarget(this, menu_selector(LevelRequestsBrowserLayer::onPreviousRequestPage)); m_leftArrow->setVisible(false); }
        if (m_rightArrow) { m_rightArrow->setTarget(this, menu_selector(LevelRequestsBrowserLayer::onNextRequestPage));   m_rightArrow->setVisible(false); }
        if (m_lastBtn)         m_lastBtn->setVisible(false);
        if (m_pageBtn)         m_pageBtn->setVisible(false);
        if (m_pageText)        m_pageText->setVisible(true);
        if (m_cancelSearchBtn) m_cancelSearchBtn->setVisible(false);

        this->ensureRefreshButton();
        this->loadRequests(true);
        return true;
    }

    // --------------------------------------------------------
    // getSearchTitle
    // --------------------------------------------------------
    std::string getSearchTitle() {
        if (this == g_requestBrowser) return "Level Requests";
        return LevelBrowserLayer::getSearchTitle();
    }

    // --------------------------------------------------------
    // Suppress loadPage when we are the request browser.
    // We own all level loading ourselves (loadRequests -> loadNextRequestLevel).
    // --------------------------------------------------------
    void loadPage(GJSearchObject* search) {
        if (this == g_requestBrowser) return;
        LevelBrowserLayer::loadPage(search);
    }

    // --------------------------------------------------------
    // Delegate callbacks from GameLevelManager
    // --------------------------------------------------------
    void loadLevelsFinished(CCArray* levels, char const* key, int type) override {
        if (this == g_requestBrowser) {
            if (!key || g_currentLevelSearchKey != key || g_nextRequest == 0) return;

            auto const& req = g_pendingRequests[g_nextRequest - 1];
            int wantedId = 0;
            if (!parseLevelId(req.levelId, wantedId)) {
                log::warn("Skipping invalid level ID in request {}.", req.id);
                ++g_unresolvedRequestCount;
            } else {
                bool found = false;
                if (levels) {
                    for (auto lv : CCArrayExt<GJGameLevel*>(levels)) {
                        if (lv && lv->m_levelID.value() == wantedId) {
                            g_requestsByLevel.emplace(lv, req);
                            g_resolvedLevels->addObject(lv);
                            found = true;
                            break;
                        }
                    }
                }
                if (!found) {
                    log::warn("No GD data for request {} (level {}).", req.id, wantedId);
                    ++g_unresolvedRequestCount;
                }
            }
            g_currentLevelSearchKey.clear();
            this->scheduleOnce(schedule_selector(LevelRequestsBrowserLayer::continueRequestLevelLookups), 0.f);
            return;
        }
        LevelBrowserLayer::loadLevelsFinished(levels, key, type);
    }

    void loadLevelsFailed(char const* key, int type) override {
        if (this == g_requestBrowser) {
            if (key && g_currentLevelSearchKey == key && g_nextRequest > 0) {
                log::warn("GD lookup failed for request {} (level {}).",
                    g_pendingRequests[g_nextRequest - 1].id,
                    g_pendingRequests[g_nextRequest - 1].levelId);
                ++g_unresolvedRequestCount;
                g_currentLevelSearchKey.clear();
                this->scheduleOnce(schedule_selector(LevelRequestsBrowserLayer::continueRequestLevelLookups), 0.f);
            }
            return;
        }
        LevelBrowserLayer::loadLevelsFailed(key, type);
    }

    void setupPageInfo(std::string info, char const* key) override {
        if (this != g_requestBrowser) LevelBrowserLayer::setupPageInfo(info, key);
    }

    // --------------------------------------------------------
    // onRefresh — hooked so our browser's native refresh button works too
    // --------------------------------------------------------
    void onRefresh(CCObject* sender) {
        if (this == g_requestBrowser) { this->loadRequests(true); return; }
        LevelBrowserLayer::onRefresh(sender);
    }

    // --------------------------------------------------------
    // onEnter — handles the "back from level view" resume path
    // --------------------------------------------------------
    void onEnter() override {
        bool isReq     = m_searchObject && m_searchObject->m_searchQuery == REQUESTS_SEARCH_QUERY;
        bool isResume  = isReq && (this != g_requestBrowser);
        bool canResume = true;

        if (isResume) {
            auto acct = GJAccountManager::sharedState();
            if (!acct || acct->m_accountID == 0 || acct->m_username.empty()) {
                log::error("Cannot resume request browser: not logged in.");
                canResume = false;
            }
            g_requestBrowser      = this;
            g_requestUsername     = canResume ? acct->m_username : "";
            g_requestLoading      = false;
            g_requestDeleting     = false;
            g_unresolvedRequestCount = 0;
            g_requestsByLevel.clear();
            g_pendingRequests.clear();
            g_nextRequest         = 0;
            g_requestPage         = 0;
            g_currentLevelSearchKey.clear();
            if (g_resolvedLevels) { g_resolvedLevels->release(); g_resolvedLevels = nullptr; }
            g_deleteRequestCallback = [this](int id) { this->deleteRequest(id); };

            if (auto mgr = GameLevelManager::sharedState()) {
                mgr->m_levelManagerDelegate = this;
            }
        } else if (isReq) {
            if (auto mgr = GameLevelManager::sharedState()) {
                mgr->m_levelManagerDelegate = this;
            }
        }

        LevelBrowserLayer::onEnter(); // safe — loadPage() is now suppressed

        if (isReq && this == g_requestBrowser) {
            this->ensureRefreshButton();
            this->unschedule(schedule_selector(LevelRequestsBrowserLayer::onAutoRefresh));
            this->schedule(schedule_selector(LevelRequestsBrowserLayer::onAutoRefresh), REQUESTS_REFRESH_SECONDS);

            if (isResume) {
                if (canResume) this->loadRequests(true);
                else showRequestError("Log in to Geometry Dash to view your requests.");
            }
        }
    }

    // --------------------------------------------------------
    // onExit — cleanup
    // --------------------------------------------------------
    void onExit() override {
        if (this == g_requestBrowser) {
            this->unschedule(schedule_selector(LevelRequestsBrowserLayer::onAutoRefresh));
            if (auto mgr = GameLevelManager::sharedState()) {
                if (mgr->m_levelManagerDelegate == this) mgr->m_levelManagerDelegate = nullptr;
            }
            g_requestBrowser      = nullptr;
            g_requestUsername.clear();
            g_requestLoading      = false;
            g_requestDeleting     = false;
            g_unresolvedRequestCount = 0;
            g_requestsByLevel.clear();
            g_pendingRequests.clear();
            g_nextRequest         = 0;
            g_requestPage         = 0;
            g_currentLevelSearchKey.clear();
            if (g_resolvedLevels) { g_resolvedLevels->release(); g_resolvedLevels = nullptr; }
            g_deleteRequestCallback = nullptr;
        }
        LevelBrowserLayer::onExit();
    }

    // --------------------------------------------------------
    // Refresh button in the bottom-right corner (standard GD style)
    // --------------------------------------------------------
    void ensureRefreshButton() {
        if (auto refreshMenu = this->getChildByID("refresh-menu")) {
            refreshMenu->setVisible(true);
            if (m_refreshBtn) {
                m_refreshBtn->setVisible(true);
            }
            if (refreshMenu->getChildrenCount() > 0) {
                return;
            }
        }
        if (this->getChildByTag(REFRESH_BUTTON_TAG)) return;

        auto sprite = CCSprite::createWithSpriteFrameName("GJ_updateBtn_001.png");
        if (!sprite) return;

        auto btn = CCMenuItemSpriteExtra::create(
            sprite,
            this,
            menu_selector(LevelRequestsBrowserLayer::onRefresh)
        );
        btn->setTag(REFRESH_BUTTON_TAG);

        auto winSize = CCDirector::sharedDirector()->getWinSize();
        auto menu = CCMenu::create();
        menu->setTag(REFRESH_BUTTON_TAG);
        menu->addChild(btn);
        menu->setPosition({winSize.width - 28.f, 28.f});
        this->addChild(menu, 10);
    }

    // --------------------------------------------------------
    // deleteRequest — called by RequestDeleteConfirm after user confirms
    // --------------------------------------------------------
    void deleteRequest(int requestId) {
        if (this != g_requestBrowser || g_requestDeleting) return;

        auto body = matjson::makeObject({
            {"action", "delete"},
            {"user", g_requestUsername},
            {"id", requestId},
        });
        g_requestDeleting = true;
        this->retain();

        async::spawn(
            web::WebRequest()
                .header("Accept", "application/json")
                .bodyJSON(body)
                .post(std::string(API_BASE) + "/requests"),
            [this, requestId](web::WebResponse resp) {
                if (this != g_requestBrowser) { this->release(); return; }
                g_requestDeleting = false;
                if (!resp.ok()) {
                    log::error("Delete failed (HTTP {}): {} {}",
                        resp.code(), resp.errorMessage(), resp.string().unwrapOr(""));
                    showRequestError(fmt::format(
                        "Could not remove request {}. Check your connection and try again.", requestId));
                } else {
                    this->loadRequests(true);
                }
                this->release();
            }
        );
    }

    // --------------------------------------------------------
    // Auto-refresh timer callback
    // --------------------------------------------------------
    void onAutoRefresh(float) { this->loadRequests(false); }

    // --------------------------------------------------------
    // Internal helpers
    // --------------------------------------------------------
    void startLoadingCircle() {
        if (!m_circle) {
            m_circle = LoadingCircle::create();
            if (m_circle) {
                m_circle->setParentLayer(this);
                m_circle->show();
            }
        }
    }

    void stopLoadingCircle() {
        if (m_circle) { m_circle->fadeAndRemove(); m_circle = nullptr; }
    }

    void finishRequestLevelLookups() {
        if (this != g_requestBrowser) return;
        g_currentLevelSearchKey.clear();
        this->setupRequestPage();
        if (m_countText) {
            m_countText->setString(fmt::format("{} requests", g_requestsByLevel.size()).c_str());
        }
        this->stopLoadingCircle();
        g_requestLoading = false;
        g_pendingRequests.clear();
        g_nextRequest = 0;
        if (g_unresolvedRequestCount > 0) {
            showRequestError(fmt::format(
                "{} request(s) could not be loaded from Geometry Dash.",
                g_unresolvedRequestCount));
            g_unresolvedRequestCount = 0;
        }
    }

    void setupRequestPage() {
        auto total     = g_resolvedLevels ? g_resolvedLevels->count() : 0u;
        auto pageCount = std::max(1u, (total + REQUESTS_PER_PAGE - 1) / REQUESTS_PER_PAGE);
        g_requestPage  = std::min(g_requestPage, pageCount - 1);
        auto first = g_requestPage * REQUESTS_PER_PAGE;
        auto last  = std::min(first + REQUESTS_PER_PAGE, total);

        auto page = CCArray::create();
        for (auto i = first; i < last; ++i)
            page->addObject(g_resolvedLevels->objectAtIndex(i));

        this->setupLevelBrowser(page);
        if (m_pageText)
            m_pageText->setString(fmt::format("{}/{}", g_requestPage + 1, pageCount).c_str());
        if (m_leftArrow)  m_leftArrow->setVisible(g_requestPage > 0);
        if (m_rightArrow) m_rightArrow->setVisible(g_requestPage + 1 < pageCount);
    }

    void onPreviousRequestPage(CCObject*) {
        if (this != g_requestBrowser || g_requestPage == 0) return;
        --g_requestPage;
        this->setupRequestPage();
    }

    void onNextRequestPage(CCObject*) {
        auto total     = g_resolvedLevels ? g_resolvedLevels->count() : 0u;
        auto pageCount = std::max(1u, (total + REQUESTS_PER_PAGE - 1) / REQUESTS_PER_PAGE);
        if (this != g_requestBrowser || g_requestPage + 1 >= pageCount) return;
        ++g_requestPage;
        this->setupRequestPage();
    }

    void continueRequestLevelLookups(float) { this->loadNextRequestLevel(); }

    void loadNextRequestLevel() {
        if (this != g_requestBrowser) return;

        while (g_nextRequest < g_pendingRequests.size()) {
            auto const& req = g_pendingRequests[g_nextRequest++];
            int levelId = 0;
            if (!parseLevelId(req.levelId, levelId)) {
                log::warn("Skipping invalid level ID in request {}.", req.id);
                ++g_unresolvedRequestCount;
                continue;
            }
            auto search = GJSearchObject::create(SearchType::Search, std::to_string(levelId));
            if (!search) {
                log::error("Could not create level search for request {}.", req.id);
                ++g_unresolvedRequestCount;
                continue;
            }
            g_currentLevelSearchKey = search->getKey();
            auto mgr = GameLevelManager::sharedState();
            if (!mgr) {
                log::error("Could not access GameLevelManager.");
                ++g_unresolvedRequestCount;
                g_currentLevelSearchKey.clear();
                continue;
            }
            mgr->m_levelManagerDelegate = this;
            mgr->getOnlineLevels(search);
            return;
        }

        this->finishRequestLevelLookups();
    }

    void loadRequests(bool showLoading = true) {
        if (this != g_requestBrowser || g_requestLoading) return;
        g_requestLoading = true;
        if (showLoading) {
            this->startLoadingCircle();
        }
        auto url = fmt::format("{}/requests?user={}", API_BASE, encodeURIComponent(g_requestUsername));
        this->retain();

        async::spawn(web::WebRequest().get(url), [this](web::WebResponse resp) {
            if (this != g_requestBrowser) { this->release(); return; }

            auto fail = [&](std::string const& msg) {
                showRequestError(msg);
                this->stopLoadingCircle();
                g_requestLoading = false;
                this->release();
            };

            if (!resp.ok()) {
                log::error("Request API error: {}", resp.errorMessage());
                return fail("Could not load requests. Check your connection and try again.");
            }
            auto parsed = resp.json();
            if (!parsed) {
                log::error("Request server returned invalid JSON.");
                return fail("The request server returned invalid data.");
            }
            auto arr = parsed.unwrap()["requests"].asArray();
            if (!arr) {
                log::error("Request server response missing requests array.");
                return fail("The request server returned an invalid request list.");
            }

            std::vector<LevelRequest> reqs;
            for (auto const& item : arr.unwrap()) {
                auto id        = item["id"].asInt().unwrapOr(0);
                auto levelId   = item["levelId"].asString().unwrapOr("");
                auto name      = item["levelName"].asString().unwrapOr("");
                auto createdAt = item["createdAt"].asInt().unwrapOr(0);
                if (id > 0 && !levelId.empty())
                    reqs.push_back({static_cast<int>(id), std::move(levelId), std::move(name), createdAt});
            }
            std::stable_sort(reqs.begin(), reqs.end(),
                [](LevelRequest const& a, LevelRequest const& b) { return a.createdAt < b.createdAt; });

            g_requestsByLevel.clear();
            g_unresolvedRequestCount = 0;
            if (g_resolvedLevels) g_resolvedLevels->release();
            g_resolvedLevels = CCArray::create();
            g_resolvedLevels->retain();
            g_pendingRequests = std::move(reqs);
            g_nextRequest     = 0;
            g_requestPage     = 0;
            g_currentLevelSearchKey.clear();
            this->loadNextRequestLevel();
            this->release();
        });
    }
};

// ============================================================
// LevelCell hook — adds the red DELETE button
// ============================================================
class $modify(LevelRequestsCell, LevelCell) {
    void loadFromLevel(GJGameLevel* level) {
        LevelCell::loadFromLevel(level);
        if (!level || !isRequestLevel(level) || !m_mainMenu ||
            m_mainMenu->getChildByTag(DELETE_BUTTON_TAG)) return;

        auto it = g_requestsByLevel.find(level);
        if (it == g_requestsByLevel.end()) return;
        int requestId = it->second.id;
        std::string levelName = it->second.name.empty()
            ? ("Level " + it->second.levelId)
            : it->second.name;

        // Original GD circular trash icon placed in the top-right corner of the cell.
        auto sprite = CCSprite::createWithSpriteFrameName("GJ_trashBtn_001.png");
        if (!sprite) {
            sprite = CCSprite::createWithSpriteFrameName("GJ_deleteBtn_001.png");
        }
        if (!sprite) return;
        sprite->setScale(0.48f);

        auto btn = CCMenuItemSpriteExtra::create(
            sprite,
            this,
            menu_selector(LevelRequestsCell::onRequestDelete)
        );
        btn->setTag(DELETE_BUTTON_TAG);

        auto ss = sprite->getScaledContentSize();
        CCPoint pos = {356.f - ss.width / 2.f - 4.f, 90.f - ss.height / 2.f - 4.f};
        if (m_button) {
            auto bp = m_button->getPosition();
            auto bs = m_button->getContentSize();
            pos = CCPointMake(
                bp.x + bs.width / 2.f - ss.width / 2.f + 2.f,
                bp.y + bs.height / 2.f + ss.height / 2.f + 7.f
            );
        }
        btn->setPosition(pos);
        m_mainMenu->addChild(btn, 10);
    }

    void onRequestDelete(CCObject*) {
        auto it = g_requestsByLevel.find(m_level);
        if (it == g_requestsByLevel.end()) return;
        int requestId = it->second.id;
        std::string name = it->second.name.empty()
            ? ("Level " + it->second.levelId)
            : it->second.name;
        geode::createQuickPopup(
            "Remove Request",
            fmt::format("Remove \"{}\" from your request list?", name),
            "Cancel",
            "Delete",
            [requestId](auto, bool btn2) {
                if (btn2 && g_deleteRequestCallback) {
                    g_deleteRequestCallback(requestId);
                }
            }
        );
    }
};

// ============================================================
// MenuLayer hook — adds the inbox button on the main menu
// ============================================================
class $modify(LevelRequestsMenuLayer, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;

        auto menu = this->getChildByID("right-side-menu");
        if (!menu) {
            log::error("Could not find right-side-menu.");
            return true;
        }

        auto sprite = CCSprite::createWithSpriteFrameName("GJ_chatBtn_001.png");
        if (!sprite) {
            log::error("Could not load comment button sprite.");
            return true;
        }
        sprite->setScale(0.8f);
        auto btn = CCMenuItemSpriteExtra::create(
            sprite,
            this,
            menu_selector(LevelRequestsMenuLayer::onLevelRequests)
        );
        btn->setID("level-requests-button");
        menu->addChild(btn);
        menu->updateLayout();
        return true;
    }

    void onLevelRequests(CCObject*) {
        auto acct = GJAccountManager::sharedState();
        if (!acct || acct->m_accountID == 0 || acct->m_username.empty()) {
            showRequestError("Log in to a Geometry Dash account to see its requests.");
            return;
        }
        auto search = GJSearchObject::create(SearchType::Search, REQUESTS_SEARCH_QUERY);
        if (!search) { showRequestError("Could not open the request browser."); return; }
        auto scene = LevelBrowserLayer::scene(search);
        if (!scene) { showRequestError("Could not open Geometry Dash's online level browser."); return; }
        CCDirector::sharedDirector()->pushScene(CCTransitionFade::create(0.5f, scene));
    }
};
