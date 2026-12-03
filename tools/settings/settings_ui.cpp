// fht_settings: the settings page. See settings_ui.h.
#include "settings_ui.h"

#include <RmlUi/Core.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <vector>

#include "conf_file.h"

namespace fht::settings {

namespace fs = std::filesystem;

Paths Paths::defaults() {
    const char* home = std::getenv("HOME");
    std::string h = home ? home : ".";
    return {h + "/.config/frame-hand-tracking", ""};  // models: where handtracking.conf says (models_dir)
}

namespace {

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
    return s;
}

// A switch's value as the tracker and the driver read it (Config::get_bool): 1/true/yes/on, 0/false/no/off; anything
// else (or nothing) is the default.
bool truthy(const std::string& v, bool def) {
    std::string s = lower(v);
    if (s == "1" || s == "true" || s == "yes" || s == "on") return true;
    if (s == "0" || s == "false" || s == "no" || s == "off") return false;
    return def;
}

// "~/x" -> $HOME/x, as Config::get_path.
std::string expand(const std::string& p) {
    const char* home = std::getenv("HOME");
    return p.rfind("~/", 0) == 0 && home ? std::string(home) + p.substr(1) : p;
}

enum class File { Tracker, Driver };
enum class Kind { Switch, Choice, Swatches };

struct Opt {
    Rml::String id, label, swatch;  // swatch: a color (#rrggbb) for color choices
    bool on = false, off = false;   // off: can't be picked (models not installed)
};

struct Row {
    Rml::String key, label, hint, kind, note;
    bool on = false, last = false, pending = false, off = false;
    std::vector<Opt> options;
};

struct Tab {
    Rml::String id, label;
    bool on = false;
};

// Each tab's rows, all built and one shown (swapping one list's rows makes RmlUi read options that just went away).
struct Card {
    Rml::String id;
    bool shown = false;
    std::vector<Row> rows;
};

struct Chip {
    Rml::String text;
    int kind = 0;  // 1 pink, 2 mint, 3 gray
};

// The hand colors offered (hand_color in driver.txt; auto = the look's own).
const char* const kColors[][2] = {{"8CC7FF", "Pale blue"}, {"4FE0C8", "Mint"}, {"FF7EB6", "Pink"},
                                   {"F4F4F8", "White"},     {"FFB35C", "Amber"}, {"A78BFA", "Violet"},
                                   {"303132", "Gray"}};

// Settings the tracker only reads when it starts: changed together, written by Apply (which restarts it).
bool needs_restart(const std::string& key) { return key == "backend" || key == "umetrack_emm"; }

}  // namespace

struct Page::Impl {
    Rml::Context* ctx;
    Paths paths;
    Hooks hooks;
    ConfFile tracker, driver;
    std::map<std::string, std::string> pending;  // restart settings waiting for Apply
    double next_poll = 0, next_status = 0;
    int running = -1;
    bool in_update = false, changed = true;
    Rml::ElementDocument* doc = nullptr;
    Rml::DataModelHandle model;

    // bound
    Rml::String tab = "tracking", error, apply_note;
    std::vector<Tab> tabs;
    std::vector<Card> cards;
    std::vector<Chip> chips;
    bool apply_shown = false, confirm_shown = false, closable = false;

    Impl(Rml::Context* c, Paths p, Hooks h)
        : ctx(c), paths(std::move(p)), hooks(std::move(h)), tracker(fs::path(paths.config_dir) / "handtracking.conf"),
          driver(fs::path(paths.config_dir) / "driver.txt") {
        closable = static_cast<bool>(hooks.close);
        tracker.load();
        driver.load();
    }

    ConfFile& file(File f) { return f == File::Tracker ? tracker : driver; }

    std::string value(File f, const std::string& key, const std::string& def) {
        if (f == File::Tracker) {
            auto it = pending.find(key);
            if (it != pending.end()) return it->second;
        }
        return file(f).get(key, def);
    }
    // A switch, read as the tracker or driver reads it.
    bool flag(File f, const std::string& key, bool def) { return truthy(value(f, key, ""), def); }
    // A choice: the readers compare these in lower case.
    std::string word(File f, const std::string& key, const std::string& def) { return lower(value(f, key, def)); }

    // The tracker's model folder: umetrack_models, else models_dir/umetrack, from handtracking.conf (--models-dir wins).
    std::string ume_dir() const {
        std::string root = !paths.models_dir.empty() ? paths.models_dir
                         : expand(tracker.get("models_dir", "~/.local/share/frame-hand-tracking/models"));
        return paths.models_dir.empty() ? expand(tracker.get("umetrack_models", root + "/umetrack")) : root + "/umetrack";
    }

    bool have(const std::string& name) const {
        std::error_code ec;
        return fs::exists(fs::path(ume_dir()) / name, ec);
    }
    bool have_meta() const {
        return have("hand_model.json") && ((have("fwdpe_1view_int8.onnx") && have("fwdpe_2view_int8.onnx")) ||
                                           (have("fwdpe_1view.onnx") && have("fwdpe_2view.onnx")));
    }
    bool have_umetrack() const {
        return have("umetrack_1view_int8.onnx") && have("umetrack_2view_int8.onnx") &&
               (have("umetrack_hand_model.json") || have("hand_model.json"));
    }

    // The tracking choice as the page shows it: auto | meta | umetrack | mediapipe (older configs: backend = umetrack
    // with umetrack_model = meta_int8 is Meta's).
    std::string backend_choice() {
        std::string b = word(File::Tracker, "backend", "auto");
        std::string m = word(File::Tracker, "umetrack_model", "");
        if (b == "umetrack" && m.rfind("meta", 0) == 0) return "meta";
        return b;
    }

    std::vector<std::string> custom_hands() const {
        std::vector<std::string> out;
        std::error_code ec;
        for (auto it = fs::directory_iterator(fs::path(paths.config_dir) / "hands", ec);
             !ec && it != fs::directory_iterator(); it.increment(ec))
            if (it->path().extension() == ".glb") out.push_back(it->path().stem().string());
        std::sort(out.begin(), out.end());
        return out;
    }

    Row choice(const char* key, const char* label, const char* hint, const std::string& cur,
               std::vector<std::pair<std::string, std::string>> opts) {
        Row r{key, label, hint, "choice"};
        for (auto& o : opts) r.options.push_back({o.first, o.second, "", o.first == cur});
        return r;
    }
    Row toggle(const char* key, const char* label, const char* hint, bool on) {
        Row r{key, label, hint, "switch"};
        r.on = on;
        return r;
    }

    void rebuild() {
        tabs = {{"tracking", "Tracking", tab == "tracking"},
                {"hands", "Hand model", tab == "hands"},
                {"gestures", "Gestures", tab == "gestures"}};
        bool enabled = flag(File::Tracker, "enabled", true);
        cards = {{"tracking"}, {"hands"}, {"gestures"}};
        for (Card& card : cards) {
            card.shown = card.id == tab;
            std::vector<Row>& rows = card.rows;
            if (card.id == "tracking") {
                rows.push_back(toggle("enabled", "Hand tracking",
                                      enabled ? "On. Turning it off asks first: your hands stop working"
                                              : "Off: no hands until it's back on",
                                      enabled));
                std::string b = backend_choice();
                Row m = choice("backend", "Tracking models", "Auto: Meta's if installed, else UmeTrack", b,
                               {{"auto", "Auto"}, {"meta", "Meta's"}, {"umetrack", "UmeTrack"}, {"mediapipe", "MediaPipe"}});
                for (Opt& o : m.options) {
                    if (o.id == "meta") o.off = !have_meta();
                    if (o.id == "umetrack") o.off = !have_umetrack();
                }
                m.pending = pending.count("backend") != 0;
                if (m.options[1].off) m.note = "Meta's models aren't installed (the installer builds them)";
                if (std::none_of(m.options.begin(), m.options.end(), [](const Opt& o) { return o.on; }))
                    m.note = "handtracking.conf has backend = " + b + " (a test setting): pick one to change it";
                rows.push_back(m);
                Row e = toggle("umetrack_emm", "Motion look-ahead", "Hands about 35 ms sooner. Only works if Meta's models exist",
                               flag(File::Tracker, "umetrack_emm", false));
                e.off = !have("emm_v1_q.onnx");
                if (e.off) e.hint = "Needs Meta's motion model (the installer's optional second firmware)";
                e.pending = pending.count("umetrack_emm") != 0;
                rows.push_back(e);
            } else if (card.id == "hands") {
                std::string hm = value(File::Driver, "hand_model", "ghost");
                Row look = choice("hand_model", "Hand model", "Shown while no game draws its own hands", lower(hm),
                                  {{"ghost", "Ghost"}, {"solid", "Solid"}, {"capsules", "Capsules"}, {"glove", "Glove"},
                                   {"off", "Off"}});
                bool builtin = std::any_of(look.options.begin(), look.options.end(), [](const Opt& o) { return o.on; });
                Row c{"hand_model", "Your models", "", "choice"};
                std::vector<std::string> mine = custom_hands();
                // Room for four on the row; the one in use always shows.
                auto used = std::find(mine.begin(), mine.end(), hm);
                if (builtin) used = mine.end();
                if (used != mine.end() && used - mine.begin() >= 4) std::iter_swap(used, mine.begin() + 3);
                for (size_t i = 0; i < mine.size() && i < 4; ++i)
                    c.options.push_back({mine[i], mine[i], "", !builtin && mine[i] == hm});
                c.hint = mine.empty() ? "Put .glb hands in ~/.config/frame-hand-tracking/hands"
                       : mine.size() <= 4 ? "From ~/.config/frame-hand-tracking/hands"
                                          : "First four of " + std::to_string(mine.size()) + "; others: hand_model in driver.txt";
                if (!builtin && used == mine.end())  // a file name or path the page doesn't list
                    look.note = "driver.txt has hand_model = " + hm;
                rows.push_back(look);
                rows.push_back(c);
                std::string col = lower(value(File::Driver, "hand_color", "auto"));
                Row s{"hand_color", "Color", "Auto: the look's own", "swatches"};
                s.options.push_back({"auto", "Auto", "", col == "auto"});
                for (auto& k : kColors) {
                    std::string id = k[0];
                    bool on = col.size() >= 6 && std::equal(id.begin(), id.end(), col.end() - 6, [](char a, char b) {
                                  return std::toupper(static_cast<unsigned char>(a)) == std::toupper(static_cast<unsigned char>(b));
                              });
                    s.options.push_back({id, k[1], "#" + id, on});
                }
                if (std::none_of(s.options.begin(), s.options.end(), [](const Opt& o) { return o.on; }))
                    s.note = "driver.txt has hand_color = " + value(File::Driver, "hand_color", "");
                rows.push_back(s);
                rows.push_back(choice("hand_model_when", "When it shows", "Auto: in the dashboard, and when no game runs",
                                      word(File::Driver, "hand_model_when", "auto"),
                                      {{"auto", "Auto"}, {"dashboard", "Dashboard"}, {"always", "Always"}}));
                rows.push_back(toggle("debug_skeleton", "Debug skeleton", "Tracked joints and the SteamVR skeleton, over the hand",
                                      flag(File::Driver, "debug_skeleton", false)));
            } else {
                rows.push_back(toggle("dashboard_gesture", "Dashboard gesture", "Palm towards you, then pinch",
                                      flag(File::Tracker, "dashboard_gesture", true)));
                std::string dh = word(File::Tracker, "dashboard_hand", "either");
                rows.push_back(choice("dashboard_hand", "Dashboard hand", "Which hand opens the dashboard",
                                      dh == "both" ? "either" : dh,  // the tracker reads both as either
                                      {{"either", "Either"}, {"left", "Left"}, {"right", "Right"}}));
                rows.push_back(toggle("passthrough_pinch", "Passthrough gesture", "Both hands' open-palm pinch, held a moment",
                                      flag(File::Tracker, "passthrough_pinch", true)));
                // streaming_hands (driver.txt): Steam Link builds each PC controller once, from what holds that hand
                // on the Frame, so the Frame's hands and late controllers can't both work while streaming.
                std::string sh = lower(value(File::Driver, "streaming_hands", "frame"));
                Row st = choice("streaming_hands", "While streaming to a PC",
                                sh == "controllers" ? "Controllers can join any time; the Frame's own windows need a controller"
                                                    : "Hands work in the Frame's own windows; controllers must be on before you stream",
                                sh == "controllers" ? "controllers" : "frame", {{"frame", "Hands"}, {"controllers", "Controllers"}});
                rows.push_back(st);
                // bfr_compat (driver.txt): hands step out of their roles while streaming with the dashboard closed,
                // so Steam Link stops filling its log (Babble Frame Runtime reads it to find the PC).
                rows.push_back(toggle("bfr_compat", "BFR compatibility",
                                      "For Babble Frame Runtime. While streaming, opening the dashboard by hand is limited to "
                                      "about 40 times a session (by controller: no limit)",
                                      flag(File::Driver, "bfr_compat", false)));
                // aim_hand_blend: 0.2 (default) = Meta's ray from the shoulder through the hand, 1 = along the hand.
                std::string ab = value(File::Tracker, "aim_hand_blend", "0.2");
                double abv = std::atof(ab.c_str());
                std::string cur = abv >= 0.99 ? "1" : std::fabs(abv - 0.2) < 0.01 ? "0.2" : "";
                Row l = choice("aim_hand_blend", "Laser direction", "Shoulder: steady, from your shoulder through the hand",
                               cur, {{"0.2", "Shoulder"}, {"1", "Hand"}});
                if (cur.empty()) l.note = "handtracking.conf has aim_hand_blend = " + ab;
                rows.push_back(l);
            }
            if (!rows.empty()) rows.back().last = true;
        }

        apply_shown = !pending.empty();
        apply_note = "Applying restarts hand tracking: your hands drop out for a second or two.";
        chips.clear();
        chips.push_back({enabled ? "Tracking on" : "Tracking off", enabled ? 2 : 1});
        std::string b = backend_now();  // what's running (not a choice waiting for Apply)
        if (b == "auto") {  // as the tracker resolves it (resolve_backend)
            std::string m = lower(tracker.get("umetrack_model", ""));
            b = m.rfind("meta", 0) == 0 || (m.empty() && have_meta()) ? "meta"
              : have_umetrack() || !m.empty()                         ? "umetrack"
                                                                      : "mediapipe";
        }
        chips.push_back({b == "meta" ? "Meta's models" : b == "umetrack" ? "UmeTrack" : b == "mediapipe" ? "MediaPipe" : b, 3});
        if (running == 0) chips.push_back({"Tracker not running", 1});
        if (model) model.DirtyAllVariables();
        changed = true;
    }

    File file_of(const std::string& key) const {
        static const char* const kDriver[] = {"hand_model", "hand_color", "hand_model_when", "debug_skeleton",
                                              "streaming_hands", "bfr_compat"};
        for (const char* k : kDriver)
            if (key == k) return File::Driver;
        return File::Tracker;
    }

    void set(const std::string& key, const std::string& v) {
        if (needs_restart(key)) {  // only umetrack_emm comes here (the models choice is on_choose's)
            std::string now = truthy(tracker.get(key, ""), false) ? "1" : "0";
            if (now == v) pending.erase(key);
            else pending[key] = v;
        } else {
            file(file_of(key)).set(key, v);
            save();
        }
        rebuild();
    }

    void save() {
        std::string e;
        for (ConfFile* f : {&tracker, &driver})
            if (f->dirty() && !f->save(e)) error = "Couldn't save: " + e;
    }

    void on_toggle(const std::string& key) {
        for (const Card& card : cards)
            for (const Row& r : card.rows)
                if (r.key == key && r.off) return;
        if (key == "enabled") {
            if (flag(File::Tracker, "enabled", true)) { confirm_shown = true; rebuild(); }  // ask first
            else set("enabled", "1");
            return;
        }
        static const std::map<std::string, bool> kDefaults = {
            {"umetrack_emm", false}, {"debug_skeleton", false}, {"dashboard_gesture", true}, {"passthrough_pinch", true},
            {"bfr_compat", false}};
        auto it = kDefaults.find(key);
        if (it == kDefaults.end()) return;
        set(key, flag(file_of(key), key, it->second) ? "0" : "1");
    }

    void on_choose(const std::string& key, const std::string& id) {
        for (const Card& card : cards)
            for (const Row& r : card.rows)
                if (r.key == key)
                    for (const Opt& o : r.options)
                        if (o.id == id && o.off) return;
        if (key == "backend") {
            // umetrack_model goes with it: Meta's need meta_int8, UmeTrack an UmeTrack variant (else the tracker reads
            // the older "umetrack + meta_int8" as Meta's), auto and MediaPipe the default.
            std::string m = tracker.get("umetrack_model", "");
            bool meta_model = lower(m).rfind("meta", 0) == 0;
            std::string want_model = id == "meta" ? (meta_model ? m : "meta_int8")
                                     : id == "umetrack" ? (meta_model || m.empty() ? "int8" : m)
                                                        : (meta_model ? "" : m);
            if (want_model != m) pending["umetrack_model"] = want_model;
            else pending.erase("umetrack_model");
            if (backend_now() == id) { pending.erase("backend"); pending.erase("umetrack_model"); rebuild(); return; }
            pending["backend"] = id;
            rebuild();
            return;
        }
        set(key, id);
    }

    // What's in the file now (not pending), as the page names it.
    std::string backend_now() {
        std::string b = lower(tracker.get("backend", "auto")), m = lower(tracker.get("umetrack_model", ""));
        return b == "umetrack" && m.rfind("meta", 0) == 0 ? "meta" : b;
    }

    void on_action(const std::string& a) {
        if (a == "close" && hooks.close) hooks.close();
        else if (a == "undo") { pending.clear(); rebuild(); }
        else if (a == "apply") {
            for (auto& kv : pending) tracker.set(kv.first, kv.second);
            pending.clear();
            save();
            if (error.empty() && hooks.restart_tracker && !hooks.restart_tracker())
                error = "Saved, but couldn't restart the tracker (systemctl --user restart fht-trackerd)";
            rebuild();
        } else if (a == "confirm_off") {
            confirm_shown = false;
            set("enabled", "0");
        } else if (a == "confirm_keep") {
            confirm_shown = false;
            rebuild();
        }
    }

    bool build_model() {
        Rml::DataModelConstructor c = ctx->CreateDataModel("page");
        if (!c) return false;
        if (auto h = c.RegisterStruct<Opt>()) {
            h.RegisterMember("id", &Opt::id);
            h.RegisterMember("label", &Opt::label);
            h.RegisterMember("swatch", &Opt::swatch);
            h.RegisterMember("on", &Opt::on);
            h.RegisterMember("off", &Opt::off);
        }
        c.RegisterArray<std::vector<Opt>>();
        if (auto h = c.RegisterStruct<Row>()) {
            h.RegisterMember("key", &Row::key);
            h.RegisterMember("label", &Row::label);
            h.RegisterMember("hint", &Row::hint);
            h.RegisterMember("kind", &Row::kind);
            h.RegisterMember("note", &Row::note);
            h.RegisterMember("on", &Row::on);
            h.RegisterMember("last", &Row::last);
            h.RegisterMember("pending", &Row::pending);
            h.RegisterMember("off", &Row::off);
            h.RegisterMember("options", &Row::options);
        }
        c.RegisterArray<std::vector<Row>>();
        if (auto h = c.RegisterStruct<Card>()) {
            h.RegisterMember("id", &Card::id);
            h.RegisterMember("shown", &Card::shown);
            h.RegisterMember("rows", &Card::rows);
        }
        c.RegisterArray<std::vector<Card>>();
        if (auto h = c.RegisterStruct<Tab>()) {
            h.RegisterMember("id", &Tab::id);
            h.RegisterMember("label", &Tab::label);
            h.RegisterMember("on", &Tab::on);
        }
        c.RegisterArray<std::vector<Tab>>();
        if (auto h = c.RegisterStruct<Chip>()) {
            h.RegisterMember("text", &Chip::text);
            h.RegisterMember("kind", &Chip::kind);
        }
        c.RegisterArray<std::vector<Chip>>();
        c.Bind("tab", &tab);
        c.Bind("tabs", &tabs);
        c.Bind("cards", &cards);
        c.Bind("chips", &chips);
        c.Bind("error", &error);
        c.Bind("apply_shown", &apply_shown);
        c.Bind("apply_note", &apply_note);
        c.Bind("confirm_shown", &confirm_shown);
        c.Bind("closable", &closable);
        auto arg = [](const Rml::VariantList& a, size_t i) { return a.size() > i ? a[i].Get<Rml::String>() : Rml::String(); };
        c.BindEventCallback("tab", [this, arg](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& a) {
            if (in_update || a.empty()) return;
            tab = arg(a, 0);
            rebuild();
        });
        c.BindEventCallback("toggle", [this, arg](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& a) {
            if (!in_update && !confirm_shown && !a.empty()) on_toggle(arg(a, 0));
        });
        c.BindEventCallback("choose", [this, arg](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& a) {
            if (!in_update && !confirm_shown && a.size() >= 2) on_choose(arg(a, 0), arg(a, 1));
        });
        c.BindEventCallback("action", [this, arg](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& a) {
            if (in_update || a.empty()) return;
            std::string what = arg(a, 0);
            if (confirm_shown && what.rfind("confirm_", 0) != 0) return;  // only the prompt's buttons while it's up
            on_action(what);
        });
        model = c.GetModelHandle();
        return true;
    }
};

bool Page::load_fonts(const std::string& assets_dir) {
    const char* faces[] = {"Inter-Regular.ttf", "Inter-Medium.ttf", "Inter-SemiBold.ttf", "JetBrainsMono-Medium.ttf"};
    bool ok = true;
    for (const char* f : faces) ok &= Rml::LoadFontFace(assets_dir + "/fonts/" + f, f[0] == 'I' && f[6] == 'R');
    return ok;
}

Page::Page(Rml::Context* ctx, const std::string& assets_dir, Paths paths, Hooks hooks)
    : d(new Impl(ctx, std::move(paths), std::move(hooks))) {
    d->rebuild();
    if (!d->build_model()) return;
    d->doc = ctx->LoadDocument(assets_dir + "/settings.rml");
    if (d->doc) d->doc->Show();
}

Page::~Page() = default;

bool Page::ok() const { return d->doc != nullptr; }

void Page::update_context() {
    d->in_update = true;
    d->ctx->Update();
    d->in_update = false;
}

bool Page::tick(double now) {
    if (now >= d->next_poll) {
        d->next_poll = now + 0.5;
        bool a = d->tracker.poll(), b = d->driver.poll();
        if (a || b) d->rebuild();
    }
    if (now >= d->next_status && d->hooks.tracker_running) {
        d->next_status = now + 3;
        int r = d->hooks.tracker_running();
        if (r != d->running) { d->running = r; d->rebuild(); }
    }
    bool c = d->changed;
    d->changed = false;
    return c;
}

void Page::show(const std::string& what) {
    if (what.rfind("tab:", 0) == 0) d->tab = what.substr(4);
    else if (what == "confirm_off") d->confirm_shown = true;
    else if (what == "closable") d->closable = true;  // the Close button, as in the app
    else if (what == "pending") { d->tab = "tracking"; d->pending["backend"] = "umetrack"; }
    // Tests: what a click does. toggle:KEY, choose:KEY:ID, action:NAME
    else if (what.rfind("toggle:", 0) == 0) d->on_toggle(what.substr(7));
    else if (what.rfind("action:", 0) == 0) d->on_action(what.substr(7));
    else if (what.rfind("choose:", 0) == 0) {
        size_t c = what.find(':', 7);
        if (c != std::string::npos) d->on_choose(what.substr(7, c - 7), what.substr(c + 1));
    }
    d->rebuild();
}

float Page::tallest(const std::string& root_id) {
    float h = 0;
    std::string keep = d->tab;
    for (const char* t : {"tracking", "hands", "gestures"}) {
        d->tab = t;
        d->rebuild();
        update_context();
        if (Rml::ElementDocument* doc = d->ctx->GetDocument(0))
            if (Rml::Element* root = doc->GetElementById(root_id))
                h = std::max(h, root->GetBox().GetSize(Rml::BoxArea::Margin).y);
    }
    d->tab = keep;
    d->rebuild();
    update_context();
    return h;
}

}  // namespace fht::settings
