#include <Geode/Geode.hpp>
#include <Geode/loader/GameEvent.hpp>
#include <Geode/ui/OverlayManager.hpp>
#include <Geode/utils/async.hpp>
#include <Geode/utils/web.hpp>

using namespace geode::prelude;

// Accepts the full link or just the widget ID.
static std::string widgetId() {
    auto url = Mod::get()->getSettingValue<std::string>("widget-url");
    auto pos = url.find("/widget/view/");
    if (pos != std::string::npos) url = url.substr(pos + 13);
    url = url.substr(0, url.find_first_of("?#/"));
    std::erase_if(url, [](char c) { return c == ' ' || c == '\n' || c == '\r'; });
    return url;
}

class HeartHud : public CCNode {
    CCLabelBMFont* m_label = nullptr;
    async::TaskHolder<web::WebResponse> m_request;
    std::string m_id;
    std::string m_token;
    int64_t m_lastMeasured = 0;
    int m_staleSeconds = 0;
    int m_wait = 0;

public:
    static HeartHud* create() {
        auto ret = new HeartHud();
        if (ret->init()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }

    bool init() override {
        if (!CCNode::init()) return false;
        m_label = CCLabelBMFont::create("-- BPM", "bigFont.fnt");
        this->addChild(m_label);
        this->layout();
        this->schedule(schedule_selector(HeartHud::tick), 1.f);
        this->tick(0.f);
        return true;
    }

    void layout() {
        auto where = Mod::get()->getSettingValue<std::string>("placement");
        auto x = static_cast<float>(Mod::get()->getSettingValue<int64_t>("offset-x"));
        auto y = static_cast<float>(Mod::get()->getSettingValue<int64_t>("offset-y"));
        auto scale = static_cast<float>(Mod::get()->getSettingValue<double>("scale"));
        auto win = CCDirector::get()->getWinSize();

        CCPoint anchor{0.5f, 0.5f};
        CCPoint pos{win.width / 2 + x, win.height / 2 - y};

        if (where.ends_with("Left")) {
            anchor.x = 0.f;
            pos.x = x;
        } else if (where.ends_with("Right")) {
            anchor.x = 1.f;
            pos.x = win.width - x;
        }
        if (where.starts_with("Top")) {
            anchor.y = 1.f;
            pos.y = win.height - y;
        } else if (where.starts_with("Bottom")) {
            anchor.y = 0.f;
            pos.y = y;
        }

        m_label->setScale(scale);
        m_label->setAnchorPoint(anchor);
        m_label->setPosition(pos);
    }

    // Messages are white, the heart rate is colored by zone.
    void show(std::string const& text, ccColor3B color = {255, 255, 255}) {
        m_label->setString(text.c_str());
        m_label->setColor(color);
    }

    static ccColor3B zoneColor(int64_t bpm) {
        if (bpm >= Mod::get()->getSettingValue<int64_t>("red-from")) return {255, 60, 60};
        if (bpm >= Mod::get()->getSettingValue<int64_t>("orange-from")) return {255, 160, 0};
        return {80, 255, 80};
    }

    void tick(float) {
        this->layout();

        auto id = widgetId();
        if (id != m_id) {
            m_request.cancel();
            m_id = id;
            m_token.clear();
            m_wait = 0;
        }
        if (m_id.empty()) return this->show("Paste Pulsoid link");

        if (m_wait > 0) {
            --m_wait;
            return;
        }
        if (m_request.isPending()) return;

        if (m_token.empty()) this->fetchToken();
        else this->fetchRate();
    }

    // Widget link -> read token. Unofficial endpoint used by the widget itself.
    void fetchToken() {
        auto body = matjson::makeObject({
            {"jsonrpc", "2.0"},
            {"method", "getWidget"},
            {"params", matjson::makeObject({{"widgetId", m_id}})},
            {"id", "1"},
        });
        auto req = web::WebRequest();
        req.header("x-rpc-method", "getWidget");
        req.timeout(asp::Duration::fromSecs(5));
        req.bodyJSON(body);

        m_request.spawn(req.post("https://pulsoid.net/v1/api/public/rpc"), [this](web::WebResponse res) {
            if (res.ok()) {
                auto parsed = res.json();
                if (parsed.isOk()) {
                    auto json = parsed.unwrap();
                    auto token = json["result"]["token"].asString();
                    if (token.isOk()) {
                        m_token = token.unwrap();
                        return;
                    }
                }
            }
            log::warn("getWidget failed, HTTP {}", res.code());
            this->show("Link error " + std::to_string(res.code()));
            m_wait = 10;
        });
    }

    void fetchRate() {
        auto req = web::WebRequest();
        req.header("Authorization", "Bearer " + m_token);
        req.timeout(asp::Duration::fromSecs(5));

        m_request.spawn(req.get("https://dev.pulsoid.net/api/v1/data/heart_rate/latest"), [this](web::WebResponse res) {
            if (res.ok()) {
                auto parsed = res.json();
                if (parsed.isErr()) return this->show("-- BPM");

                auto json = parsed.unwrap();
                auto bpm = json["data"]["heart_rate"].asInt();
                auto measured = json["measured_at"].asInt();
                if (bpm.isErr() || measured.isErr()) return this->show("-- BPM");

                // No new measurement for 15 s: the watch is probably not sending.
                int64_t stamp = measured.unwrap();
                m_staleSeconds = stamp == m_lastMeasured ? m_staleSeconds + 1 : 0;
                m_lastMeasured = stamp;

                if (m_staleSeconds >= 15) return this->show("-- BPM");
                return this->show(std::to_string(bpm.unwrap()) + " BPM", zoneColor(bpm.unwrap()));
            }

            log::warn("heart_rate failed, HTTP {}", res.code());
            if (res.code() == 401 || res.code() == 403) {
                m_token.clear();
                m_wait = 5;
                this->show("Token rejected " + std::to_string(res.code()));
            } else if (res.code() == 412) {
                m_wait = 3;
                this->show("No data");
            } else {
                m_wait = 5;
                this->show("-- BPM");
            }
        });
    }
};

// OverlayManager is drawn above every scene and is not paused with the level.
// Geode clears it on texture reload, so the HUD is added after each load.
$on_game(TexturesLoaded) {
    auto overlay = OverlayManager::get();
    overlay->removeChildByID("heart-hud"_spr);
    if (auto hud = HeartHud::create()) {
        hud->setID("heart-hud"_spr);
        overlay->addChild(hud, 1000);
    }
}
