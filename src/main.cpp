// Live Collab: full build.
// Written without compiling, so expect a few small API fixes.
// Lines marked VERIFY are the most likely to need adjusting to your Geode / GD version.
// All websocket calls live in the NETWORK SHIM below: if networking won't build, fix only that part.
#include <Geode/Geode.hpp>
#include <Geode/modify/EditorPauseLayer.hpp>
#include <Geode/modify/EditorUI.hpp>
#include <Geode/modify/LevelEditorLayer.hpp>
#include <Geode/modify/GameObject.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/utils/web.hpp>
#include <Geode/utils/cocos.hpp>
#include <matjson.hpp>
#include <random>
#include <unordered_set>
#include <functional>

using namespace geode::prelude;

static const std::string SERVER_URL = "ws://YOUR_SERVER_IP:8080"; // change this
static constexpr int PROTO = 1; // must match PROTO in server.js; bump both when messages change

// =====================================================================
// NETWORK SHIM: the ONLY place that touches websockets.
// =====================================================================
namespace net {
    static web::WebSocket sock; // VERIFY: Geode's websocket type

    static void open(std::string const& url,
                     std::function<void(std::string const&)> onText,
                     std::function<void()> onClosed) {
        sock.connect(url); // VERIFY
        sock.onMessage([onText](std::string const& t) { // VERIFY
            Loader::get()->queueInMainThread([onText, t] { onText(t); });
        });
        sock.onClose([onClosed] { // VERIFY
            Loader::get()->queueInMainThread([onClosed] { onClosed(); });
        });
    }
    static void send(std::string const& text) { sock.send(text); } // VERIFY
    static void close() { sock.close(); }                          // VERIFY
}

// =====================================================================
// shared state
// =====================================================================
struct Member { std::string mid, name, status, perm; bool online = false; };
struct LibLevel { std::string key, name, ownerName; bool mine = false; };

struct Collab {
    static Collab& get() { static Collab c; return c; }

    bool active = false;          // socket open
    bool waiting = false;         // waiting for the host to accept you
    bool applyingRemote = false;  // stops echo loops
    bool playtesting = false;     // YOU are playtesting
    bool isHost = false;
    bool creating = false;        // you pressed Create (keep your level as is)
    std::string code, myId, mode = "all", perm = "all";
    LevelEditorLayer* lel = nullptr;

    std::unordered_map<std::string, GameObject*> objs;
    std::unordered_map<std::string, CCNode*> cursors, ghosts;   // OTHER players only, never you
    std::unordered_map<std::string, CCPoint> cursorTargets, ghostTargets;
    std::unordered_map<std::string, ccColor4F> colors;
    std::unordered_map<std::string, std::string> names;
    std::unordered_set<std::string> prevSelected;                // for sending the final state of an edit

    std::vector<std::function<void()>> held;  // others' changes, held while you playtest
    std::vector<Member> members;              // host's inbox / list
    std::vector<LibLevel> library;            // levels people shared
    int lastPendingCount = 0;

    CCPoint pointer = ccp(0, 0), lastSent = ccp(-99999, -99999);

    bool inRoom() const { return active && !waiting && !myId.empty(); }
    void send(matjson::Value msg) { if (active) net::send(msg.dump()); }
};

static std::string newUuid() {
    static std::mt19937_64 rng{std::random_device{}()};
    return fmt::format("{:016x}{:016x}", rng(), rng());
}

// stable id for this player, saved on this device (the server uses it for ownership)
static std::string myUid() {
    auto uid = Mod::get()->getSavedValue<std::string>("uid", "");
    if (uid.empty()) {
        uid = newUuid();
        Mod::get()->setSavedValue("uid", uid);
    }
    return uid;
}

static std::string permText(std::string const& p) {
    if (p == "own") return "Own objects only";
    if (p == "view") return "View only";
    if (p == "default") return "Default";
    return "Edit everything";
}

// =====================================================================
// rooms you've joined before (saved on this device, codes never shown)
// stored as "CODE|label"
// =====================================================================
using SavedRoom = std::pair<std::string, std::string>;

static std::vector<SavedRoom> loadRooms() {
    std::vector<SavedRoom> out;
    for (auto& entry : Mod::get()->getSavedValue<std::vector<std::string>>("rooms", {})) {
        auto bar = entry.find('|');
        if (bar == std::string::npos) continue;
        out.push_back({entry.substr(0, bar), entry.substr(bar + 1)});
    }
    return out;
}
static void saveRooms(std::vector<SavedRoom> const& rooms) {
    std::vector<std::string> raw;
    for (auto& [code, label] : rooms) raw.push_back(code + "|" + label);
    Mod::get()->setSavedValue("rooms", raw);
}
static void rememberRoom(std::string const& code, std::string const& label) {
    auto rooms = loadRooms();
    for (auto& r : rooms) if (r.first == code) { r.second = label; saveRooms(rooms); return; }
    rooms.push_back({code, label});
    saveRooms(rooms);
}
static void forgetRoom(std::string const& code) {
    auto rooms = loadRooms();
    rooms.erase(std::remove_if(rooms.begin(), rooms.end(),
        [&](SavedRoom const& r) { return r.first == code; }), rooms.end());
    saveRooms(rooms);
}

// =====================================================================
// every GameObject gets a UUID so all clients agree on which object is which
// =====================================================================
class $modify(CollabObject, GameObject) {
    struct Fields {
        std::string uuid;
        std::string lastSaved; // last save string we know the others have
    };
};

static void trackObject(GameObject* o, std::string const& uuid) {
    auto& c = Collab::get();
    auto* co = static_cast<CollabObject*>(o);
    co->m_fields->uuid = uuid;
    if (c.lel) co->m_fields->lastSaved = std::string(o->getSaveString(c.lel));
    c.objs[uuid] = o;
}

// =====================================================================
// other players: colored cursor (with name) and playtest ghost
// =====================================================================
static void addPlayer(matjson::Value const& p) {
    auto& c = Collab::get();
    auto id = p["id"].asString().unwrapOr("");
    auto col = p["color"];
    c.colors[id] = ccc4f(
        col[0].asInt().unwrapOr(255) / 255.f,
        col[1].asInt().unwrapOr(255) / 255.f,
        col[2].asInt().unwrapOr(255) / 255.f, 1.f);
    c.names[id] = p["name"].asString().unwrapOr("Player");
}

static ccColor4F colorOf(std::string const& id) {
    auto& c = Collab::get();
    return c.colors.count(id) ? c.colors[id] : ccc4f(1, 1, 1, 1);
}

static CCNode* makeCursor(std::string const& id) {
    auto& c = Collab::get();
    auto col = colorOf(id);
    auto node = CCNode::create();

    auto arrow = CCDrawNode::create();
    CCPoint pts[3] = { ccp(0, 0), ccp(0, -22), ccp(14, -15) }; // pointer shape, tip at (0,0)
    arrow->drawPolygon(pts, 3, col, 1.5f, ccc4f(0, 0, 0, 1));
    node->addChild(arrow);

    auto label = CCLabelBMFont::create(c.names[id].c_str(), "chatFont.fnt");
    label->setScale(0.55f);
    label->setColor(ccc3((GLubyte)(col.r * 255), (GLubyte)(col.g * 255), (GLubyte)(col.b * 255)));
    label->setAnchorPoint(ccp(0, 1));
    label->setPosition(ccp(14, -22));
    node->addChild(label);
    return node;
}

static CCNode* makeGhost(std::string const& id) {
    auto& c = Collab::get();
    auto col = colorOf(id);
    auto node = CCNode::create();

    auto box = CCDrawNode::create();
    box->drawRect(ccp(-15, -15), ccp(15, 15), ccc4f(col.r, col.g, col.b, 0.35f), 2.f, col);
    node->addChild(box);

    auto label = CCLabelBMFont::create(c.names[id].c_str(), "chatFont.fnt");
    label->setScale(0.5f);
    label->setPosition(ccp(0, 28));
    node->addChild(label);
    return node;
}

static void setCursor(std::string const& id, float x, float y) {
    auto& c = Collab::get();
    if (id == c.myId || !c.lel) return;
    auto& node = c.cursors[id];
    if (!node) {
        node = makeCursor(id);
        node->setPosition(ccp(x, y));
        c.lel->m_objectLayer->addChild(node, 1000);
    }
    c.cursorTargets[id] = ccp(x, y);
}

static void setGhost(std::string const& id, float x, float y) {
    auto& c = Collab::get();
    if (id == c.myId || !c.lel) return;
    auto& node = c.ghosts[id];
    if (!node) {
        node = makeGhost(id);
        node->setPosition(ccp(x, y));
        c.lel->m_objectLayer->addChild(node, 999);
    }
    c.ghostTargets[id] = ccp(x, y);
}

static void removePlayerNodes(std::string const& id) {
    auto& c = Collab::get();
    if (c.cursors.count(id)) { c.cursors[id]->removeFromParent(); c.cursors.erase(id); }
    if (c.ghosts.count(id)) { c.ghosts[id]->removeFromParent(); c.ghosts.erase(id); }
    c.cursorTargets.erase(id);
    c.ghostTargets.erase(id);
}

// =====================================================================
// applying other players' object changes
// =====================================================================
static void applyAdd(std::string const& uuid, std::string const& data) {
    auto& c = Collab::get();
    if (!c.lel || c.objs.count(uuid)) return;
    c.applyingRemote = true;
    auto arr = c.lel->createObjectsFromString(data, true, true); // VERIFY signature
    if (arr && arr->count() > 0) trackObject(static_cast<GameObject*>(arr->objectAtIndex(0)), uuid);
    c.applyingRemote = false;
}

static void applyDelete(std::string const& uuid) {
    auto& c = Collab::get();
    auto it = c.objs.find(uuid);
    if (it == c.objs.end() || !c.lel) return;
    c.applyingRemote = true;
    if (c.lel->m_editorUI) c.lel->m_editorUI->deselectObject(it->second); // VERIFY: avoid a dangling selection
    c.lel->removeObject(it->second, true);
    c.objs.erase(it);
    c.applyingRemote = false;
}

static void clearLevel() {
    auto& c = Collab::get();
    if (!c.lel) return;
    std::vector<GameObject*> all;
    for (auto o : CCArrayExt<GameObject*>(c.lel->m_objects)) all.push_back(o);
    c.applyingRemote = true;
    for (auto o : all) {
        if (c.lel->m_editorUI) c.lel->m_editorUI->deselectObject(o); // VERIFY
        c.lel->removeObject(o, true);
    }
    c.objs.clear();
    c.applyingRemote = false;
}

// While you playtest, others' changes wait here so nothing shifts under you.
// When you go back to the editor they all appear, in order.
static void runOrHold(std::function<void()> fn) {
    auto& c = Collab::get();
    if (c.playtesting) c.held.push_back(std::move(fn));
    else fn();
}
static void flushHeld() {
    auto& c = Collab::get();
    auto list = std::move(c.held);
    c.held.clear();
    for (auto& fn : list) fn();
}

// =====================================================================
// shared level library helpers
// =====================================================================
static GJGameLevel* findLocalLevel(std::string const& name) {
    auto levels = LocalLevelManager::get()->m_localLevels; // VERIFY
    if (!levels) return nullptr;
    for (auto lvl : CCArrayExt<GJGameLevel*>(levels)) {
        if (std::string(lvl->m_levelName) == name) return lvl;
    }
    return nullptr;
}

static void shareLevel(std::string const& name) {
    auto lvl = findLocalLevel(name);
    if (!lvl) return;
    std::string data = lvl->m_levelString;
    if (data.empty()) {
        Notification::create("Open and save that level first", NotificationIcon::Warning)->show();
        return;
    }
    Collab::get().send(matjson::makeObject({
        {"type", "lib_share"}, {"name", name}, {"data", data}}));
}

static void unshareLevel(std::string const& name) {
    Collab::get().send(matjson::makeObject({{"type", "lib_unshare"}, {"name", name}}));
}

static void createLocalCopy(std::string const& name, std::string const& data) {
    auto lvl = GJGameLevel::create();
    lvl->m_levelName = name + " (copy)";
    lvl->m_levelString = data;
    lvl->m_levelType = GJLevelType::Editor; // VERIFY
    LocalLevelManager::get()->m_localLevels->insertObject(lvl, 0); // VERIFY
    Notification::create("Saved a copy in your created levels", NotificationIcon::Success)->show();
}

// =====================================================================
// connection
// =====================================================================
static void disconnectCollab() {
    auto& c = Collab::get();
    if (c.active) net::close();
    for (auto& [id, n] : c.cursors) n->removeFromParent();
    for (auto& [id, n] : c.ghosts) n->removeFromParent();
    c.cursors.clear(); c.ghosts.clear(); c.cursorTargets.clear(); c.ghostTargets.clear();
    c.active = c.waiting = c.isHost = c.creating = false;
    c.myId.clear(); c.code.clear();
    c.members.clear(); c.library.clear(); c.held.clear();
    c.lastPendingCount = 0;
}

static void onMessage(std::string const& text) {
    auto parsed = matjson::parse(text);
    if (!parsed) return;
    auto m = parsed.unwrap();
    auto type = m["type"].asString().unwrapOr("");
    auto& c = Collab::get();

    if (type == "joined") {
        c.waiting = false;
        c.myId = m["you"]["id"].asString().unwrapOr("");
        c.code = m["code"].asString().unwrapOr("");
        c.isHost = m["you"]["host"].asBool().unwrapOr(false);
        c.mode = m["mode"].asString().unwrapOr("all");
        c.perm = m["perm"].asString().unwrapOr("all");
        auto hostName = m["hostName"].asString().unwrapOr("");
        rememberRoom(c.code, hostName.empty() ? std::string("Saved room") : hostName + "'s room");
        for (auto& p : m["players"].asArray().unwrapOr({})) addPlayer(p);
        if (!c.creating) clearLevel(); // joining: your editor now shows the room's level
        c.creating = false;
        for (auto& [uuid, val] : m["objects"]) applyAdd(uuid, val.asString().unwrapOr(""));
        Notification::create("Collab connected", NotificationIcon::Success)->show();

    } else if (type == "pending") {
        c.waiting = true;
        Notification::create("Waiting for the host to accept you", NotificationIcon::Info)->show();

    } else if (type == "mode") {
        c.mode = m["mode"].asString().unwrapOr("all");

    } else if (type == "perm") {
        auto p = m["perm"].asString().unwrapOr("all");
        if (p != c.perm) {
            c.perm = p;
            Notification::create("Your access: " + permText(p), NotificationIcon::Info)->show();
        }

    } else if (type == "members") {
        c.members.clear();
        int pendingCount = 0;
        for (auto& e : m["list"].asArray().unwrapOr({})) {
            Member mem;
            mem.mid = e["mid"].asString().unwrapOr("");
            mem.name = e["name"].asString().unwrapOr("Player");
            mem.status = e["status"].asString().unwrapOr("pending");
            mem.perm = e["perm"].asString().unwrapOr("default");
            mem.online = e["online"].asBool().unwrapOr(false);
            if (mem.status == "pending") pendingCount++;
            c.members.push_back(mem);
        }
        if (pendingCount > c.lastPendingCount) {
            Notification::create("Someone wants to join (Collab > Members)", NotificationIcon::Info)->show();
        }
        c.lastPendingCount = pendingCount;

    } else if (type == "library") {
        c.library.clear();
        for (auto& e : m["levels"].asArray().unwrapOr({})) {
            LibLevel l;
            l.key = e["key"].asString().unwrapOr("");
            l.name = e["name"].asString().unwrapOr("");
            l.ownerName = e["ownerName"].asString().unwrapOr("");
            l.mine = e["mine"].asBool().unwrapOr(false);
            c.library.push_back(l);
        }

    } else if (type == "lib_data") {
        createLocalCopy(m["name"].asString().unwrapOr("Level"), m["data"].asString().unwrapOr(""));

    } else if (type == "player_join") {
        addPlayer(m["player"]);

    } else if (type == "player_leave") {
        removePlayerNodes(m["id"].asString().unwrapOr(""));

    } else if (type == "add" || type == "edit") {
        auto uuid = m["uuid"].asString().unwrapOr("");
        auto data = m["data"].asString().unwrapOr("");
        bool isEdit = (type == "edit");
        runOrHold([uuid, data, isEdit] {
            if (isEdit) applyDelete(uuid); // an edit replaces the object
            applyAdd(uuid, data);
        });

    } else if (type == "delete") {
        auto uuid = m["uuid"].asString().unwrapOr("");
        runOrHold([uuid] { applyDelete(uuid); });

    } else if (type == "revert") {
        // the server refused your change: put the object back how it was
        auto uuid = m["uuid"].asString().unwrapOr("");
        std::string data = m["data"].isString() ? m["data"].asString().unwrapOr("") : "";
        runOrHold([uuid, data] {
            applyDelete(uuid);
            if (!data.empty()) applyAdd(uuid, data);
        });
        Notification::create("You can't change that object", NotificationIcon::Error)->show();

    } else if (type == "cursor") {
        setCursor(m["id"].asString().unwrapOr(""),
                  (float)m["x"].asDouble().unwrapOr(0), (float)m["y"].asDouble().unwrapOr(0));

    } else if (type == "ghost") {
        setGhost(m["id"].asString().unwrapOr(""),
                 (float)m["x"].asDouble().unwrapOr(0), (float)m["y"].asDouble().unwrapOr(0));

    } else if (type == "ghost_stop") {
        auto id = m["id"].asString().unwrapOr("");
        if (c.ghosts.count(id)) { c.ghosts[id]->removeFromParent(); c.ghosts.erase(id); }
        c.ghostTargets.erase(id);

    } else if (type == "error_soft") {
        FLAlertLayer::create("Collab", m["message"].asString().unwrapOr("Error"), "OK")->show();

    } else if (type == "error") {
        FLAlertLayer::create("Collab", m["message"].asString().unwrapOr("Error"), "OK")->show();
        disconnectCollab();
    }
}

static void connectAndSend(matjson::Value firstMessage) {
    auto& c = Collab::get();
    if (c.active) return;
    c.active = true;
    net::open(SERVER_URL, [](std::string const& t) { onMessage(t); }, [] {
        if (Collab::get().active) {
            Notification::create("Collab disconnected", NotificationIcon::Warning)->show();
            disconnectCollab();
        }
    });
    c.send(firstMessage);
}

static void joinRoomByCode(std::string const& code) {
    connectAndSend(matjson::makeObject({
        {"type", "join"}, {"proto", PROTO}, {"uid", myUid()}, {"code", code},
        {"name", GJAccountManager::get()->m_username}}));
}

// joining replaces the objects in the editor you're in, so ask first
static void confirmJoin(std::string const& code) {
    geode::createQuickPopup(
        "Join room",
        "Joining <cy>replaces everything in this editor</c> with the room's level.\n"
        "Use an <cg>empty level</c>, and don't save over a level you care about.",
        "Cancel", "Join",
        [code](auto, bool join) { if (join) joinRoomByCode(code); });
}

// =====================================================================
// my own pointer on touch devices
// =====================================================================
class $modify(CollabUI, EditorUI) {
    bool ccTouchBegan(CCTouch* t, CCEvent* e) {
        Collab::get().pointer = t->getLocation();
        return EditorUI::ccTouchBegan(t, e);
    }
    void ccTouchMoved(CCTouch* t, CCEvent* e) {
        Collab::get().pointer = t->getLocation();
        EditorUI::ccTouchMoved(t, e);
    }
};

// =====================================================================
// editor hooks
// =====================================================================
class $modify(CollabEditor, LevelEditorLayer) {
    struct Fields { float tCursor = 0.f, tEdit = 0.f, tScan = 0.f; };

    bool init(GJGameLevel* level, bool noUI) {
        if (!LevelEditorLayer::init(level, noUI)) return false;
        auto& c = Collab::get();
        c.lel = this;
        c.cursors.clear(); c.ghosts.clear();       // old layer is gone, so are its nodes
        c.cursorTargets.clear(); c.ghostTargets.clear();
        c.objs.clear(); c.held.clear(); c.prevSelected.clear();
        c.playtesting = false;
        return true;
    }

    // VERIFY: playtest function names in your bindings
    void onPlaytest() {
        Collab::get().playtesting = true;
        LevelEditorLayer::onPlaytest();
    }
    void onStopPlaytest() {
        LevelEditorLayer::onStopPlaytest();
        auto& c = Collab::get();
        c.playtesting = false;
        if (c.inRoom()) c.send(matjson::makeObject({{"type", "ghost_stop"}}));
        flushHeld(); // now show everything that changed while you were playing
    }

    GameObject* createObject(int key, CCPoint pos, bool undo) {
        auto obj = LevelEditorLayer::createObject(key, pos, undo);
        auto& c = Collab::get();
        if (obj && c.inRoom() && !c.applyingRemote) {
            auto uuid = newUuid();
            trackObject(obj, uuid);
            c.send(matjson::makeObject({
                {"type", "add"}, {"uuid", uuid},
                {"data", std::string(obj->getSaveString(this))}}));
        }
        return obj;
    }

    void removeObject(GameObject* obj, bool noUndo) {
        auto& c = Collab::get();
        auto uuid = static_cast<CollabObject*>(obj)->m_fields->uuid;
        LevelEditorLayer::removeObject(obj, noUndo);
        if (!uuid.empty()) {
            c.objs.erase(uuid);
            if (c.inRoom() && !c.applyingRemote) {
                c.send(matjson::makeObject({{"type", "delete"}, {"uuid", uuid}}));
            }
        }
    }

    // sends moves, rotations, scales, colors, groups, trigger settings: anything that
    // changes an object's save string while it is selected
    void syncEdits() {
        auto& c = Collab::get();
        if (!m_editorUI) return;

        std::unordered_set<std::string> now;
        auto addSel = [&](GameObject* o) {
            if (!o) return;
            auto& u = static_cast<CollabObject*>(o)->m_fields->uuid;
            if (!u.empty()) now.insert(u);
        };
        addSel(m_editorUI->m_selectedObject); // VERIFY
        if (m_editorUI->m_selectedObjects) {   // VERIFY
            for (auto o : CCArrayExt<GameObject*>(m_editorUI->m_selectedObjects)) addSel(o);
        }

        // check last tick's selection once more so the final state after deselecting is sent
        auto check = now;
        for (auto& u : c.prevSelected) check.insert(u);

        for (auto& u : check) {
            auto it = c.objs.find(u);
            if (it == c.objs.end()) continue;
            auto obj = it->second;
            auto save = std::string(obj->getSaveString(this));
            auto& last = static_cast<CollabObject*>(obj)->m_fields->lastSaved;
            if (save != last) {
                last = save;
                c.send(matjson::makeObject({{"type", "edit"}, {"uuid", u}, {"data", save}}));
            }
        }
        c.prevSelected = std::move(now);
    }

    // catches objects made by paste, duplicate, undo, etc. that skipped createObject
    void scanNewObjects() {
        auto& c = Collab::get();
        std::vector<GameObject*> fresh;
        for (auto o : CCArrayExt<GameObject*>(m_objects)) {
            if (static_cast<CollabObject*>(o)->m_fields->uuid.empty()) fresh.push_back(o);
        }
        for (auto o : fresh) {
            auto uuid = newUuid();
            trackObject(o, uuid);
            c.send(matjson::makeObject({
                {"type", "add"}, {"uuid", uuid}, {"data", std::string(o->getSaveString(this))}}));
        }
    }

    void update(float dt) {
        LevelEditorLayer::update(dt);
        auto& c = Collab::get();
        if (!c.inRoom()) return;

        // glide other players' cursors and ghosts toward their latest position
        float k = std::min(1.f, dt * 15.f);
        for (auto& [id, node] : c.cursors) {
            auto it = c.cursorTargets.find(id);
            if (it == c.cursorTargets.end()) continue;
            node->setPosition(node->getPosition() + (it->second - node->getPosition()) * k);
            node->setScale(1.f / m_objectLayer->getScale()); // same size on screen when zooming
        }
        for (auto& [id, node] : c.ghosts) {
            auto it = c.ghostTargets.find(id);
            if (it == c.ghostTargets.end()) continue;
            node->setPosition(node->getPosition() + (it->second - node->getPosition()) * k);
        }

        auto f = m_fields.self();
        f->tCursor += dt; f->tEdit += dt; f->tScan += dt;

        if (c.playtesting) {
            // send my playtest position (others see a ghost)
            if (f->tCursor >= 0.05f) {
                f->tCursor = 0.f;
                auto p = m_player1->getPosition(); // VERIFY
                c.send(matjson::makeObject({{"type", "ghost"}, {"x", p.x}, {"y", p.y}}));
            }
            return;
        }

        if (f->tEdit >= 0.1f) { f->tEdit = 0.f; syncEdits(); }
        if (f->tScan >= 0.5f) { f->tScan = 0.f; scanNewObjects(); }

        // send MY pointer, 20 times per second, only if it moved
        if (f->tCursor >= 0.05f) {
            f->tCursor = 0.f;
#ifdef GEODE_IS_DESKTOP
            c.pointer = geode::cocos::getMousePos(); // VERIFY: mouse position on PC
#endif
            auto levelPos = m_objectLayer->convertToNodeSpace(c.pointer); // handles scroll + zoom
            if (ccpDistance(levelPos, c.lastSent) >= 0.5f) {
                c.lastSent = levelPos;
                c.send(matjson::makeObject({
                    {"type", "cursor"}, {"x", levelPos.x}, {"y", levelPos.y}}));
            }
        }
    }
};

// =====================================================================
// UI helpers
// =====================================================================
static CCMenuItemSpriteExtra* smallButton(char const* text, float scale, std::function<void()> fn) {
    auto spr = ButtonSprite::create(text);
    spr->setScale(scale);
    return CCMenuItemExt::createSpriteExtra(spr, [fn](auto) { fn(); });
}

static CCLabelBMFont* smallLabel(std::string const& text, float scale, CCPoint pos, CCNode* parent) {
    auto l = CCLabelBMFont::create(text.c_str(), "bigFont.fnt");
    l->setScale(scale);
    l->setPosition(pos);
    parent->addChild(l);
    return l;
}

// "<" and ">" for lists longer than one page
static void addPager(CCNode* parent, CCSize size, int page, int total, int perPage,
                     std::function<void(int)> goTo) {
    int pages = (total + perPage - 1) / perPage;
    if (pages <= 1) return;
    auto menu = CCMenu::create();
    menu->setPosition(0, 0);
    parent->addChild(menu);
    if (page > 0) {
        auto b = smallButton("<", 0.5f, [goTo, page] { goTo(page - 1); });
        b->setPosition(size.width / 2 - 40, 22);
        menu->addChild(b);
    }
    if (page < pages - 1) {
        auto b = smallButton(">", 0.5f, [goTo, page] { goTo(page + 1); });
        b->setPosition(size.width / 2 + 40, 22);
        menu->addChild(b);
    }
    smallLabel(fmt::format("{}/{}", page + 1, pages), 0.4f, ccp(size.width / 2, 22), parent);
}

// =====================================================================
// My levels: pick which of your levels collaborators can see (all start hidden)
// =====================================================================
class ShareLevelsPopup : public Popup<> {
    int m_page = 0;
    static constexpr int PER_PAGE = 5;

    bool setup() override {
        this->setTitle("Share my levels");
        auto size = m_mainLayer->getContentSize();
        smallLabel("Checked = collaborators can see and copy it", 0.32f,
                   ccp(size.width / 2, size.height - 42), m_mainLayer);

        auto levels = LocalLevelManager::get()->m_localLevels; // VERIFY
        std::vector<std::string> names;
        if (levels) for (auto lvl : CCArrayExt<GJGameLevel*>(levels)) names.push_back(lvl->m_levelName);

        auto menu = CCMenu::create();
        menu->setPosition(0, 0);
        m_mainLayer->addChild(menu);

        float y = size.height - 75.f;
        for (int i = m_page * PER_PAGE; i < (int)names.size() && i < (m_page + 1) * PER_PAGE; i++) {
            auto name = names[i];
            auto label = CCLabelBMFont::create(name.c_str(), "bigFont.fnt");
            label->limitLabelWidth(190.f, 0.45f, 0.1f);
            label->setAnchorPoint(ccp(0, 0.5f));
            label->setPosition(20.f, y);
            m_mainLayer->addChild(label);

            bool shared = false;
            for (auto& l : Collab::get().library) if (l.mine && l.name == name) shared = true;

            // VERIFY: createTogglerWithStandardSprites; isToggled() is the state BEFORE the tap
            auto toggler = CCMenuItemExt::createTogglerWithStandardSprites(0.6f, [name](CCMenuItemToggler* t) {
                bool turnOn = !t->isToggled();
                if (turnOn) shareLevel(name);
                else unshareLevel(name);
            });
            toggler->toggle(shared);
            toggler->setPosition(size.width - 40.f, y);
            menu->addChild(toggler);
            y -= 30.f;
        }
        if (names.empty()) smallLabel("No levels yet", 0.45f, size / 2, m_mainLayer);

        addPager(m_mainLayer, size, m_page, (int)names.size(), PER_PAGE, [this](int p) {
            this->onClose(nullptr);
            ShareLevelsPopup::create(p)->show();
        });
        return true;
    }

public:
    static ShareLevelsPopup* create(int page = 0) {
        auto ret = new ShareLevelsPopup();
        ret->m_page = page;
        if (ret->initAnchored(300.f, 250.f)) { ret->autorelease(); return ret; }
        delete ret;
        return nullptr;
    }
};

// =====================================================================
// Shared with me: other people's shared levels, with Save copy
// =====================================================================
class SharedWithMePopup : public Popup<> {
    int m_page = 0;
    static constexpr int PER_PAGE = 5;

    bool setup() override {
        this->setTitle("Shared with me");
        auto size = m_mainLayer->getContentSize();

        std::vector<LibLevel> others;
        for (auto& l : Collab::get().library) if (!l.mine) others.push_back(l);

        if (others.empty()) {
            smallLabel("Nothing shared yet", 0.45f, size / 2, m_mainLayer);
            return true;
        }
        auto menu = CCMenu::create();
        menu->setPosition(0, 0);
        m_mainLayer->addChild(menu);

        float y = size.height - 60.f;
        for (int i = m_page * PER_PAGE; i < (int)others.size() && i < (m_page + 1) * PER_PAGE; i++) {
            auto l = others[i];
            auto label = CCLabelBMFont::create((l.name + " - " + l.ownerName).c_str(), "bigFont.fnt");
            label->limitLabelWidth(170.f, 0.4f, 0.1f);
            label->setAnchorPoint(ccp(0, 0.5f));
            label->setPosition(15.f, y);
            m_mainLayer->addChild(label);

            auto b = smallButton("Save copy", 0.5f, [key = l.key] {
                Collab::get().send(matjson::makeObject({{"type", "lib_get"}, {"key", key}}));
            });
            b->setPosition(size.width - 55.f, y);
            menu->addChild(b);
            y -= 32.f;
        }
        addPager(m_mainLayer, size, m_page, (int)others.size(), PER_PAGE, [this](int p) {
            this->onClose(nullptr);
            SharedWithMePopup::create(p)->show();
        });
        return true;
    }

public:
    static SharedWithMePopup* create(int page = 0) {
        auto ret = new SharedWithMePopup();
        ret->m_page = page;
        if (ret->initAnchored(320.f, 250.f)) { ret->autorelease(); return ret; }
        delete ret;
        return nullptr;
    }
};

// =====================================================================
// Members (host): join requests, enable / disable / remove, per-person access
// =====================================================================
static void memberSet(std::string const& mid, std::string const& status,
                      std::string const& perm, bool remove) {
    auto& c = Collab::get();
    auto msg = matjson::makeObject({{"type", "member_set"}, {"mid", mid}});
    if (remove) msg["remove"] = true;
    if (!status.empty()) msg["status"] = status;
    if (!perm.empty()) msg["perm"] = perm;
    c.send(msg);

    // update the local list right away so the popup looks right
    for (auto it = c.members.begin(); it != c.members.end(); ++it) {
        if (it->mid != mid) continue;
        if (remove) { c.members.erase(it); break; }
        if (!status.empty()) it->status = status;
        if (!perm.empty()) it->perm = perm;
        break;
    }
}

static std::string nextPerm(std::string const& p) {
    if (p == "default") return "all";
    if (p == "all") return "own";
    if (p == "own") return "view";
    return "default";
}

class MembersPopup : public Popup<> {
    int m_page = 0;
    static constexpr int PER_PAGE = 5;

    bool setup() override {
        this->setTitle("Members");
        auto size = m_mainLayer->getContentSize();
        auto& members = Collab::get().members;

        if (members.empty()) {
            smallLabel("Nobody yet. Share your room code.", 0.4f, size / 2, m_mainLayer);
            return true;
        }
        auto menu = CCMenu::create();
        menu->setPosition(0, 0);
        m_mainLayer->addChild(menu);

        float y = size.height - 60.f;
        for (int i = m_page * PER_PAGE; i < (int)members.size() && i < (m_page + 1) * PER_PAGE; i++) {
            auto mem = members[i];
            std::string tag = mem.status == "pending" ? " (request)"
                            : mem.status == "disabled" ? " (off)"
                            : mem.online ? " (online)" : "";
            auto label = CCLabelBMFont::create((mem.name + tag).c_str(), "bigFont.fnt");
            label->limitLabelWidth(110.f, 0.4f, 0.1f);
            label->setAnchorPoint(ccp(0, 0.5f));
            label->setPosition(12.f, y);
            m_mainLayer->addChild(label);

            auto reopen = [this] {
                int p = m_page;
                this->onClose(nullptr);
                MembersPopup::create(p)->show();
            };
            auto add = [&](CCMenuItemSpriteExtra* b, float fromRight) {
                b->setPosition(size.width - fromRight, y);
                menu->addChild(b);
            };

            if (mem.status == "pending") {
                add(smallButton("Accept", 0.45f, [mid = mem.mid, reopen] {
                    memberSet(mid, "approved", "", false); reopen(); }), 95.f);
                add(smallButton("Deny", 0.45f, [mid = mem.mid, reopen] {
                    memberSet(mid, "", "", true); reopen(); }), 35.f);
            } else if (mem.status == "disabled") {
                add(smallButton("On", 0.45f, [mid = mem.mid, reopen] {
                    memberSet(mid, "approved", "", false); reopen(); }), 80.f);
                add(smallButton("X", 0.45f, [mid = mem.mid, reopen] {
                    memberSet(mid, "", "", true); reopen(); }), 25.f);
            } else {
                add(smallButton(permText(mem.perm).c_str(), 0.4f, [mid = mem.mid, p = mem.perm, reopen] {
                    memberSet(mid, "", nextPerm(p), false); reopen(); }), 125.f);
                add(smallButton("Off", 0.45f, [mid = mem.mid, reopen] {
                    memberSet(mid, "disabled", "", false); reopen(); }), 62.f);
                add(smallButton("X", 0.45f, [mid = mem.mid, reopen] {
                    memberSet(mid, "", "", true); reopen(); }), 22.f);
            }
            y -= 32.f;
        }
        addPager(m_mainLayer, size, m_page, (int)members.size(), PER_PAGE, [this](int p) {
            this->onClose(nullptr);
            MembersPopup::create(p)->show();
        });
        return true;
    }

public:
    static MembersPopup* create(int page = 0) {
        auto ret = new MembersPopup();
        ret->m_page = page;
        if (ret->initAnchored(340.f, 250.f)) { ret->autorelease(); return ret; }
        delete ret;
        return nullptr;
    }
};

// =====================================================================
// My rooms: rooms you've been in, join with one tap
// =====================================================================
class RoomsPopup : public Popup<> {
    bool setup() override {
        this->setTitle("My rooms");
        auto size = m_mainLayer->getContentSize();
        auto rooms = loadRooms();

        if (rooms.empty()) {
            smallLabel("No saved rooms yet", 0.5f, size / 2, m_mainLayer);
            return true;
        }
        auto menu = CCMenu::create();
        menu->setPosition(0, 0);
        m_mainLayer->addChild(menu);

        float y = size.height - 60.f;
        int shown = 0;
        for (auto& [code, label] : rooms) {
            if (++shown > 5) break;
            auto name = CCLabelBMFont::create(label.c_str(), "bigFont.fnt");
            name->limitLabelWidth(130.f, 0.4f, 0.1f);
            name->setAnchorPoint(ccp(0, 0.5f));
            name->setPosition(20.f, y);
            m_mainLayer->addChild(name);

            auto j = smallButton("Join", 0.55f, [this, code = code] {
                this->onClose(nullptr);
                confirmJoin(code);
            });
            j->setPosition(size.width - 95.f, y);
            menu->addChild(j);

            auto d = smallButton("X", 0.55f, [this, code = code] {
                forgetRoom(code);
                this->onClose(nullptr);
                RoomsPopup::create()->show();
            });
            d->setPosition(size.width - 35.f, y);
            menu->addChild(d);
            y -= 32.f;
        }
        return true;
    }

public:
    static RoomsPopup* create() {
        auto ret = new RoomsPopup();
        if (ret->initAnchored(300.f, 250.f)) { ret->autorelease(); return ret; }
        delete ret;
        return nullptr;
    }
};

// =====================================================================
// Main Collab popup (the room code is masked, so streaming is safe)
// =====================================================================
class CollabPopup : public Popup<> {
    TextInput* m_input = nullptr;
    CCLabelBMFont* m_codeLabel = nullptr;
    bool m_shown = false;

    static std::string mask(std::string const& s) { return std::string(s.size(), '*'); }

    bool setup() override {
        this->setTitle("Live Collab");
        auto size = m_mainLayer->getContentSize();
        auto& c = Collab::get();
        auto menu = CCMenu::create();
        menu->setPosition(0, 0);
        m_mainLayer->addChild(menu);
        auto place = [&](CCMenuItemSpriteExtra* b, float x, float y) { b->setPosition(x, y); menu->addChild(b); };

        // ----- not connected: create or join -----
        if (!c.active) {
            m_input = TextInput::create(200.f, "Room code", "bigFont.fnt");
            m_input->setPasswordMode(true); // hides what you type
            m_input->setPosition(size.width / 2, size.height - 80.f);
            m_mainLayer->addChild(m_input);

            place(smallButton("Create", 0.8f, [this] { doCreate(); }), size.width / 2 - 95.f, size.height - 140.f);
            place(smallButton("Join", 0.8f, [this] { doJoin(); }), size.width / 2, size.height - 140.f);
            place(smallButton("My rooms", 0.8f, [this] {
                this->onClose(nullptr);
                RoomsPopup::create()->show();
            }), size.width / 2 + 95.f, size.height - 140.f);
            return true;
        }

        // ----- connected, but waiting for the host to accept you -----
        if (c.waiting || c.myId.empty()) {
            smallLabel("Waiting for the host to accept you...", 0.45f, size / 2 + ccp(0, 20), m_mainLayer);
            place(smallButton("Cancel", 0.8f, [this] { disconnectCollab(); this->onClose(nullptr); }),
                  size.width / 2, size.height / 2 - 30.f);
            return true;
        }

        // ----- in a room -----
        m_codeLabel = smallLabel(mask(c.code), 0.7f, ccp(size.width / 2, size.height - 62.f), m_mainLayer);
        place(smallButton("Show", 0.7f, [this] {
            m_shown = !m_shown;
            auto code = Collab::get().code;
            m_codeLabel->setString(m_shown ? code.c_str() : mask(code).c_str());
        }), size.width / 2 - 80.f, size.height - 98.f);
        place(smallButton("Copy", 0.7f, [] {
            clipboard::write(Collab::get().code);
            Notification::create("Code copied", NotificationIcon::Success)->show();
        }), size.width / 2, size.height - 98.f);
        place(smallButton("Leave", 0.7f, [this] { disconnectCollab(); this->onClose(nullptr); }),
              size.width / 2 + 80.f, size.height - 98.f);

        // access setting: everyone sees theirs; the host can change the default
        auto accessLabel = smallLabel(
            c.isHost ? "Default access: " + permText(c.mode) : "Your access: " + permText(c.perm),
            0.38f, ccp(size.width / 2, size.height - 135.f), m_mainLayer);
        if (c.isHost) {
            auto setMode = [accessLabel](char const* text, char const* mode) {
                return smallButton(text, 0.55f, [accessLabel, mode] {
                    Collab::get().mode = mode;
                    accessLabel->setString(("Default access: " + permText(mode)).c_str());
                    Collab::get().send(matjson::makeObject({
                        {"type", "set_mode"}, {"mode", std::string(mode)}}));
                });
            };
            place(setMode("Everyone", "all"), size.width / 2 - 85.f, size.height - 165.f);
            place(setMode("Own only", "own"), size.width / 2, size.height - 165.f);
            place(setMode("View only", "view"), size.width / 2 + 85.f, size.height - 165.f);
        }

        // bottom row
        int pendingCount = 0;
        for (auto& m : c.members) if (m.status == "pending") pendingCount++;
        float rowY = 45.f;
        if (c.isHost) {
            place(smallButton(pendingCount ? fmt::format("Members ({})", pendingCount).c_str() : "Members",
                              0.6f, [this] { this->onClose(nullptr); MembersPopup::create()->show(); }),
                  size.width / 2 - 100.f, rowY);
        }
        place(smallButton("My levels", 0.6f, [this] { this->onClose(nullptr); ShareLevelsPopup::create()->show(); }),
              size.width / 2 + (c.isHost ? 0.f : -50.f), rowY);
        place(smallButton("Shared", 0.6f, [this] { this->onClose(nullptr); SharedWithMePopup::create()->show(); }),
              size.width / 2 + (c.isHost ? 100.f : 50.f), rowY);
        return true;
    }

    void doCreate() {
        auto lel = Collab::get().lel;
        if (!lel) return;
        // upload the current level so everyone starts from it
        auto objs = matjson::Value::object();
        for (auto obj : CCArrayExt<GameObject*>(lel->m_objects)) {
            auto uuid = newUuid();
            trackObject(obj, uuid);
            objs[uuid] = std::string(obj->getSaveString(lel));
        }
        Collab::get().creating = true;
        connectAndSend(matjson::makeObject({
            {"type", "create"}, {"proto", PROTO}, {"uid", myUid()},
            {"name", GJAccountManager::get()->m_username},
            {"header", ""}, {"objects", objs}}));
        this->onClose(nullptr);
    }

    void doJoin() {
        auto code = m_input->getString();
        if (code.empty()) return;
        this->onClose(nullptr);
        confirmJoin(code);
    }

public:
    static CollabPopup* create() {
        auto ret = new CollabPopup();
        if (ret->initAnchored(300.f, 250.f)) { ret->autorelease(); return ret; }
        delete ret;
        return nullptr;
    }
};

// =====================================================================
// Collab button in the editor pause menu + refresh shared levels when you save
// =====================================================================
class $modify(CollabPause, EditorPauseLayer) {
    void customSetup() {
        EditorPauseLayer::customSetup();
        auto win = CCDirector::get()->getWinSize();
        auto menu = CCMenu::create();
        menu->setPosition(win.width - 50, 30);
        menu->addChild(CCMenuItemExt::createSpriteExtra(
            ButtonSprite::create("Collab"), [](auto) { CollabPopup::create()->show(); }));
        this->addChild(menu);
    }

    // VERIFY: saveLevel exists on EditorPauseLayer in your bindings
    void saveLevel() {
        EditorPauseLayer::saveLevel();
        auto& c = Collab::get();
        if (!c.inRoom()) return;
        for (auto& l : c.library) if (l.mine) shareLevel(l.name); // push the saved version
    }
};
