#include "modobject.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>

#include "log.h"

namespace wwmi12 {
namespace {

struct Section {
    std::string name;  // Lower case.
    std::vector<std::string> lines;
};

std::string Lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(tolower(c)); });
    return s;
}

std::string Trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

std::vector<std::string> Split(const std::string& s, const std::string& by) {
    std::vector<std::string> out;
    size_t at = 0, next;
    while ((next = s.find(by, at)) != std::string::npos) {
        out.push_back(s.substr(at, next - at));
        at = next + by.size();
    }
    out.push_back(s.substr(at));
    return out;
}

bool KeyValue(const std::string& line, std::string* key, std::string* value) {
    size_t eq = line.find('=');
    if (eq == std::string::npos) return false;
    *key = Lower(Trim(line.substr(0, eq)));
    *value = Trim(line.substr(eq + 1));
    return true;
}

std::wstring Widen(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::vector<Section> ReadSections(const std::wstring& path) {
    std::vector<Section> out;
    std::ifstream f(path, std::ios::binary);
    std::string line;
    while (std::getline(f, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == ';') continue;
        if (line[0] == '[') {
            size_t end = line.find(']');
            out.push_back({Lower(end == std::string::npos ? line.substr(1) : line.substr(1, end - 1)), {}});
        } else if (!out.empty()) {
            out.back().lines.push_back(line);
        }
    }
    return out;
}

const Section* FindSection(const std::vector<Section>& sections, const std::string& lowerName) {
    for (const Section& s : sections) {
        if (s.name == lowerName) return &s;
    }
    return nullptr;
}

// Only toggles decide anything here. Terms about other state, such as $mod_enabled
// or "ResourceX !== null", describe WWMI's own bookkeeping and count as true.
using Vars = std::map<std::string, int>;

// 3DMigoto expressions: numbers, $variables, ( ), ! and unary -, * /, + -, comparisons,
// && and ||. A value is unknown when it depends on anything else (resources, shader
// slots, WWMI's namespaced variables), and unknown spreads, except where && and ||
// are decided without it.
class Evaluator {
public:
    Evaluator(const std::string& text, const Vars& vars) : s_(text), vars_(vars) {}

    std::optional<double> Run() {
        auto v = Or();
        Skip();
        return i_ == s_.size() ? v : std::nullopt;
    }

private:
    using Value = std::optional<double>;

    void Skip() {
        while (i_ < s_.size() && isspace(static_cast<unsigned char>(s_[i_]))) ++i_;
    }
    bool Eat(const char* op) {
        Skip();
        const size_t n = std::strlen(op);
        if (s_.compare(i_, n, op) != 0) return false;
        i_ += n;
        return true;
    }
    static Value Bool(bool b) { return b ? 1.0 : 0.0; }

    Value Or() {
        Value left = And();
        while (Eat("||")) {
            const Value right = And();
            if ((left && *left != 0) || (right && *right != 0)) {
                left = 1.0;
            } else {
                left = left && right ? Value(0.0) : std::nullopt;
            }
        }
        return left;
    }
    Value And() {
        Value left = Compare();
        while (Eat("&&")) {
            const Value right = Compare();
            if ((left && *left == 0) || (right && *right == 0)) {
                left = 0.0;
            } else {
                left = left && right ? Value(1.0) : std::nullopt;
            }
        }
        return left;
    }
    Value Compare() {
        Value left = Add();
        for (;;) {
            if (Eat("===") || Eat("!==")) {  // Resource identity: never known here.
                Add();
                left = std::nullopt;
            } else if (Eat("==")) {
                const Value r = Add();
                left = left && r ? Bool(*left == *r) : std::nullopt;
            } else if (Eat("!=")) {
                const Value r = Add();
                left = left && r ? Bool(*left != *r) : std::nullopt;
            } else if (Eat("<=")) {
                const Value r = Add();
                left = left && r ? Bool(*left <= *r) : std::nullopt;
            } else if (Eat(">=")) {
                const Value r = Add();
                left = left && r ? Bool(*left >= *r) : std::nullopt;
            } else if (Eat("<")) {
                const Value r = Add();
                left = left && r ? Bool(*left < *r) : std::nullopt;
            } else if (Eat(">")) {
                const Value r = Add();
                left = left && r ? Bool(*left > *r) : std::nullopt;
            } else {
                return left;
            }
        }
    }
    Value Add() {
        Value left = Multiply();
        for (;;) {
            if (Eat("+")) {
                const Value r = Multiply();
                left = left && r ? Value(*left + *r) : std::nullopt;
            } else if (Eat("-")) {
                const Value r = Multiply();
                left = left && r ? Value(*left - *r) : std::nullopt;
            } else {
                return left;
            }
        }
    }
    Value Multiply() {
        Value left = Unary();
        for (;;) {
            if (Eat("*")) {
                const Value r = Unary();
                left = left && r ? Value(*left * *r) : std::nullopt;
            } else if (Eat("/")) {
                const Value r = Unary();
                left = left && r && *r != 0 ? Value(*left / *r) : std::nullopt;
            } else {
                return left;
            }
        }
    }
    Value Unary() {
        if (Eat("!")) {
            const Value v = Unary();
            return v ? Bool(*v == 0) : std::nullopt;
        }
        if (Eat("-")) {
            const Value v = Unary();
            return v ? Value(-*v) : std::nullopt;
        }
        return Primary();
    }
    Value Primary() {
        Skip();
        if (i_ >= s_.size()) return std::nullopt;
        const char c = s_[i_];
        if (c == '(') {
            ++i_;
            const Value v = Or();
            Eat(")");
            return v;
        }
        if (isdigit(static_cast<unsigned char>(c)) || c == '.') {
            char* end = nullptr;
            const double v = std::strtod(s_.c_str() + i_, &end);
            i_ = static_cast<size_t>(end - s_.c_str());
            return v;
        }
        // $name, $\namespace\name, ResourceX, ps-t0, null, time...
        const size_t start = i_;
        while (i_ < s_.size() && (isalnum(static_cast<unsigned char>(s_[i_])) || strchr("$_\\.", s_[i_]) ||
                                  (s_[i_] == '-' && i_ > start && s_[start] != '$'))) {
            ++i_;
        }
        if (i_ == start) {
            ++i_;  // Not an expression; consume it so parsing ends.
            return std::nullopt;
        }
        const std::string name = Lower(s_.substr(start, i_ - start));
        if (name[0] != '$' || name.find('\\') != std::string::npos) return std::nullopt;
        const auto it = vars_.find(name);
        return it == vars_.end() ? std::nullopt : Value(it->second);
    }

    const std::string& s_;
    const Vars& vars_;
    size_t i_ = 0;
};

std::optional<double> Evaluate(const std::string& expression, const Vars& vars) { return Evaluator(expression, vars).Run(); }

// An unknown condition counts as true: what it depends on is WWMI's own state,
// which is true for a mod that is running.
bool EvalCondition(const std::string& condition, const Vars& vars) {
    const auto v = Evaluate(condition, vars);
    return !v || *v != 0;
}

// "$x = expression" for the mod's own variables. Unknown values leave x unchanged.
bool Assign(const std::string& key, const std::string& value, Vars& vars) {
    if (key.empty() || key[0] != '$' || key.find('\\') != std::string::npos) return false;
    if (const auto v = Evaluate(Lower(value), vars)) vars[key] = static_cast<int>(std::lround(*v));
    return true;
}

// Calls line(text) for each line of the section that its if/elif/else blocks leave
// active. Conditions use vars as they are when reached, as assignments may change them.
template <class F>
void ForActiveLines(const Section& section, const Vars& vars, F&& line) {
    struct Block {
        bool parent, taken, active;
    };
    std::vector<Block> stack;
    const auto active = [&] { return stack.empty() || stack.back().active; };
    for (const std::string& text : section.lines) {
        const std::string low = Lower(text);
        if (low.rfind("if ", 0) == 0) {
            const bool parent = active();
            const bool on = parent && EvalCondition(low.substr(3), vars);
            stack.push_back({parent, on, on});
        } else if ((low.rfind("elif ", 0) == 0 || low.rfind("else if ", 0) == 0) && !stack.empty()) {
            Block& b = stack.back();
            const bool on = !b.taken && b.parent && EvalCondition(low.substr(low[1] == 'l' && low[2] == 'i' ? 5 : 8), vars);
            b.taken = b.taken || on;
            b.active = on;
        } else if (low == "else" && !stack.empty()) {
            Block& b = stack.back();
            b.active = b.parent && !b.taken;
            b.taken = true;
        } else if (low == "endif" && !stack.empty()) {
            stack.pop_back();
        } else if (active()) {
            line(text);
        }
    }
}

Vars ReadToggles(const std::vector<Section>& sections, const std::string& relative, const std::wstring& userIni,
                 const std::map<std::string, int>* toggles) {
    Vars vars;
    for (const Section& s : sections) {
        if (s.name.rfind("key", 0) != 0) continue;
        for (const std::string& line : s.lines) {
            std::string key, value;
            if (KeyValue(line, &key, &value) && key[0] == '$') vars[key] = 0;
        }
    }
    // Other globals keep their declared value, so "if $body == 1" takes its else
    // branch until something sets it. WWMI's bookkeeping stays unknown: those are all
    // true once a mod is running.
    static const char* const kBookkeeping[] = {"$mod_enabled", "$object_detected", "$merge_status", "$mod_id", "$active",
                                               "$state_id", "$required_wwmi", "$object_guid", "$mesh_vertex", "$shapekey_vertex"};
    if (const Section* constants = FindSection(sections, "constants")) {
        for (const std::string& raw : constants->lines) {
            std::string line = Lower(raw);
            size_t at = line.find('$');
            if (line.rfind("global", 0) != 0 || at == std::string::npos) continue;
            size_t eq = line.find('=', at);
            const std::string name = Trim(line.substr(at, eq == std::string::npos ? std::string::npos : eq - at));
            bool bookkeeping = false;
            for (const char* prefix : kBookkeeping) bookkeeping = bookkeeping || name.rfind(prefix, 0) == 0;
            if (bookkeeping || vars.count(name)) continue;
            vars[name] = eq == std::string::npos ? 0 : std::atoi(line.c_str() + eq + 1);
        }
    }

    // 3DMigoto stores these as $\mods\<lower case path>\<var> = value.
    std::string prefix = "$\\mods\\" + Lower(relative) + "\\";
    std::replace(prefix.begin(), prefix.end(), '/', '\\');
    std::ifstream f(userIni, std::ios::binary);
    std::string line;
    while (std::getline(f, line)) {
        std::string key, value;
        if (!KeyValue(Trim(line), &key, &value) || key.rfind(prefix, 0) != 0) continue;
        auto it = vars.find("$" + key.substr(prefix.size()));
        if (it == vars.end()) continue;
        try {
            it->second = static_cast<int>(std::stof(value));
        } catch (...) {
        }
    }
    if (toggles) {
        for (const auto& [name, value] : *toggles) {
            if (vars.count(name)) vars[name] = value;
        }
    }
    return vars;
}

// 3DMigoto key names: VK_ constants, or a single character.
int VirtualKey(const std::string& lowerName) {
    static const std::map<std::string, int> kNames = {
        {"vk_left", VK_LEFT}, {"vk_right", VK_RIGHT}, {"vk_up", VK_UP}, {"vk_down", VK_DOWN},
        {"vk_home", VK_HOME}, {"vk_end", VK_END}, {"vk_insert", VK_INSERT}, {"vk_delete", VK_DELETE},
        {"vk_prior", VK_PRIOR}, {"vk_next", VK_NEXT}, {"vk_space", VK_SPACE}, {"vk_tab", VK_TAB},
        {"vk_multiply", VK_MULTIPLY}, {"vk_add", VK_ADD}, {"vk_subtract", VK_SUBTRACT}, {"vk_divide", VK_DIVIDE},
        {"vk_decimal", VK_DECIMAL}};
    const auto it = kNames.find(lowerName);
    if (it != kNames.end()) return it->second;
    if (lowerName.rfind("vk_numpad", 0) == 0 && lowerName.size() == 10 && isdigit(static_cast<unsigned char>(lowerName[9]))) {
        return VK_NUMPAD0 + (lowerName[9] - '0');
    }
    if (lowerName.size() >= 4 && lowerName.rfind("vk_f", 0) == 0) {
        const int n = std::atoi(lowerName.c_str() + 4);
        if (n >= 1 && n <= 24) return VK_F1 + n - 1;
    }
    if (lowerName.size() == 1) {
        const SHORT scan = VkKeyScanA(lowerName[0]);
        if (scan != -1) return scan & 0xff;
    }
    return 0;
}

std::vector<ModKey> ParseKeys(const std::vector<Section>& sections, const std::string& relative) {
    std::vector<ModKey> keys;
    for (const Section& s : sections) {
        if (s.name.rfind("key", 0) != 0) continue;
        ModKey key;
        std::string type = "cycle";
        for (const std::string& line : s.lines) {
            std::string k, value;
            if (!KeyValue(line, &k, &value)) continue;
            if (k == "key") {
                // Modifiers come first; the key itself is the last word.
                const std::string low = Lower(value);
                key.vk = VirtualKey(low.substr(low.find_last_of(" \t") == std::string::npos ? 0 : low.find_last_of(" \t") + 1));
            } else if (k == "type") {
                type = Lower(value);
            } else if (k == "condition") {
                const std::string low = Lower(value);
                key.whenVisible = low.find("$active") != std::string::npos || low.find("$object_detected") != std::string::npos;
            } else if (k[0] == '$') {
                key.var = k;
                for (const std::string& part : Split(value, ",")) key.values.push_back(std::atoi(Trim(part).c_str()));
            }
        }
        if (type != "cycle" || !key.vk || key.var.empty() || key.values.empty()) {
            LogError("%s: [%s] not supported (type %s)", relative.c_str(), s.name.c_str(), type.c_str());
            continue;
        }
        keys.push_back(std::move(key));
    }
    return keys;
}

constexpr int kMaxTextureSlot = 64;
constexpr int kMaxRunDepth = 4;
constexpr char kRabbitResource[] = "resource\\rabbitfx\\";
constexpr char kRabbitSetTextures[] = "commandlist\\rabbitfx\\settextures";

// Walks a section's if/elif/else/endif blocks and any command lists it runs, keeping
// the active drawindexed lines with the ps-t assignments in force at each one.
struct DrawWalker {
    const std::vector<Section>& sections;
    Vars& vars;
    std::function<int(const std::string&)> textureIndex;
    std::vector<ModDraw> draws;
    std::map<int, int> bound;  // ps-t slot to texture index.
    // RabbitFX textures: given to Resource\RabbitFX\*, then taken by its SetTextures.
    std::array<int, rabbitfx::kRoleCount> rabbitGiven = NoRabbit(), rabbitActive = NoRabbit();

    static std::array<int, rabbitfx::kRoleCount> NoRabbit() {
        std::array<int, rabbitfx::kRoleCount> none;
        none.fill(-1);
        return none;
    }

    void Walk(const Section& section, int depth) {
        ForActiveLines(section, vars, [&](const std::string& line) { Apply(line, depth); });
    }

    void Apply(const std::string& line, int depth) {
        std::string key, value;
        if (!KeyValue(line, &key, &value)) return;
        if (Assign(key, value, vars)) return;
        if (key == "drawindexed") {
            const auto parts = Split(value, ",");
            if (parts.size() != 3) return;
            try {
                ModDraw d{static_cast<uint32_t>(std::stoul(Trim(parts[0]))), static_cast<uint32_t>(std::stoul(Trim(parts[1]))),
                          std::stoi(Trim(parts[2])), {}};
                for (auto [slot, texture] : bound) d.textures.push_back({slot, texture});
                d.rabbit = rabbitActive;
                draws.push_back(std::move(d));
            } catch (...) {
            }
        } else if (key.rfind(kRabbitResource, 0) == 0) {
            const int role = rabbitfx::RoleFromResourceName(key.substr(sizeof(kRabbitResource) - 1));
            if (role >= 0) rabbitGiven[role] = textureIndex(Lower(value).rfind("ref ", 0) == 0 ? Trim(value.substr(4)) : value);
        } else if (key == "run" && Lower(value) == kRabbitSetTextures) {
            // RabbitFX empties its inputs after taking them.
            rabbitActive = rabbitGiven;
            rabbitGiven = NoRabbit();
        } else if (key.rfind("ps-t", 0) == 0) {
            const int slot = std::atoi(key.c_str() + 4);
            if (slot < 0 || slot >= kMaxTextureSlot) return;
            const std::string name = Lower(value).rfind("ref ", 0) == 0 ? Trim(value.substr(4)) : value;
            const int texture = textureIndex(name);
            if (texture >= 0) {
                bound[slot] = texture;
            } else {
                bound.erase(slot);
            }
        } else if (key == "run" && depth < kMaxRunDepth) {
            if (const Section* list = FindSection(sections, Lower(value))) Walk(*list, depth + 1);
        }
    }
};

// What [Present] does each frame to the mod's own variables, such as deriving
// "$draw_component_3 = ($swapvar_booba == 0)" from its toggles.
void RunPresent(const std::vector<Section>& sections, Vars& vars) {
    std::function<void(const Section&, int)> run = [&](const Section& section, int depth) {
        ForActiveLines(section, vars, [&](const std::string& line) {
            std::string key, value;
            if (!KeyValue(line, &key, &value) || Assign(key, value, vars)) return;
            if (key == "run" && depth < kMaxRunDepth) {
                if (const Section* list = FindSection(sections, Lower(value))) run(*list, depth + 1);
            }
        });
    };
    for (const Section& s : sections) {
        if (s.name == "present") run(s, 0);
    }
}

bool ReadBufferResource(const std::vector<Section>& sections, const std::string& name, const std::wstring& dir, ModBufferFile* out) {
    const Section* s = FindSection(sections, Lower(name));
    if (!s) return false;
    for (const std::string& line : s->lines) {
        std::string key, value;
        if (!KeyValue(line, &key, &value)) continue;
        if (key == "filename") {
            std::replace(value.begin(), value.end(), '/', '\\');
            out->path = dir + L"\\" + Widen(value);
        }
        if (key == "stride") {
            try {
                out->stride = static_cast<uint32_t>(std::stoul(value));
            } catch (...) {
            }
        }
    }
    return !out->path.empty();
}

// A number, or a [Constants] global that holds one.
uint32_t NumberOrConstant(const std::vector<Section>& sections, const std::string& text) {
    const std::string value = Lower(Trim(text));
    if (value.empty()) return 0;
    if (value[0] != '$') return static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 10));
    if (const Section* constants = FindSection(sections, "constants")) {
        for (const std::string& raw : constants->lines) {
            const std::string line = Lower(raw);
            const size_t at = line.find(value), eq = line.find('=', at == std::string::npos ? 0 : at);
            if (line.rfind("global", 0) != 0 || at == std::string::npos || eq == std::string::npos) continue;
            if (Trim(line.substr(at, eq - at)) == value) return static_cast<uint32_t>(std::strtoul(line.c_str() + eq + 1, nullptr, 10));
        }
    }
    return 0;
}

// What the mod tells WWMI's ShapeKeyOverrider: "$\WWMIv1\shapekey_checksum = N", or
// the same per batch with "_batch0" and "_batch1" and the batches' entry offsets.
ModShapeKeys ParseShapeKeys(const std::vector<Section>& sections, const std::wstring& dir) {
    constexpr char kPrefix[] = "$\\wwmiv1\\shapekey_";
    std::map<int, ModShapeKeyBatch> batches;
    for (const Section& s : sections) {
        for (const std::string& line : s.lines) {
            std::string key, value;
            if (!KeyValue(line, &key, &value) || key.rfind(kPrefix, 0) != 0) continue;
            std::string field = key.substr(sizeof(kPrefix) - 1);
            int batch = 0;
            const size_t at = field.rfind("_batch");
            if (at != std::string::npos && at + 7 == field.size() && isdigit(static_cast<unsigned char>(field.back()))) {
                batch = field.back() - '0';
                field.resize(at);
            }
            if (field == "checksum") batches[batch].checksum = NumberOrConstant(sections, value);
            if (field == "vertex_offset_original") batches[batch].originalOffset = NumberOrConstant(sections, value);
            if (field == "vertex_offset_custom") batches[batch].customOffset = NumberOrConstant(sections, value);
        }
    }
    ModShapeKeys keys;
    if (batches.empty() || !ReadBufferResource(sections, "ResourceShapeKeyOffsetBuffer", dir, &keys.offsets) ||
        !ReadBufferResource(sections, "ResourceShapeKeyVertexIdBuffer", dir, &keys.vertexIds) ||
        !ReadBufferResource(sections, "ResourceShapeKeyVertexOffsetBuffer", dir, &keys.vertexOffsets)) {
        return {};
    }
    // Batch n reads offsets 128 * n onwards, so keep their places.
    for (int i = 0; i <= batches.rbegin()->first; ++i) keys.batches.push_back(batches[i]);
    return keys;
}

}  // namespace

std::optional<ModObject> ParseModObject(const std::wstring& ini, const std::string& relative, const std::wstring& userIni,
                                        uint32_t hash, const std::map<std::string, int>* toggles) {
    const std::vector<Section> sections = ReadSections(ini);
    Vars vars = ReadToggles(sections, relative, userIni, toggles);
    RunPresent(sections, vars);
    const std::wstring dir = ini.substr(0, ini.find_last_of(L'\\'));

    ModObject object;
    object.hash = hash;
    object.name = relative;

    std::map<std::string, int> textureIds;
    const auto textureIndex = [&](const std::string& name) {
        const std::string low = Lower(name);
        auto it = textureIds.find(low);
        if (it != textureIds.end()) return it->second;
        ModBufferFile file;
        int index = -1;
        if (ReadBufferResource(sections, low, dir, &file) && file.path.size() > 4 &&
            _wcsicmp(file.path.c_str() + file.path.size() - 4, L".dds") == 0) {
            index = static_cast<int>(object.textures.size());
            object.textures.push_back(file.path);
        }
        textureIds[low] = index;
        return index;
    };
    // Numbered in file order before any branch is walked, so a toggle cannot renumber them.
    for (const Section& s : sections) {
        if (s.name.rfind("resource", 0) == 0) textureIndex(s.name);
    }
    object.keys = ParseKeys(sections, relative);
    for (const ModKey& key : object.keys) {
        const auto it = vars.find(key.var);
        object.toggles[key.var] = it == vars.end() ? 0 : it->second;
    }

    // Remap ids: the order the remapped blend buffers are built in, and each one's bone count.
    std::map<std::string, int> remapIds;
    if (const Section* init = FindSection(sections, "commandlistinitializeblendremaps")) {
        int id = -1;
        for (const std::string& line : init->lines) {
            std::string key, value;
            if (!KeyValue(line, &key, &value)) continue;
            if (key == "$\\wwmiv1\\blend_remap_id") {
                id = std::atoi(value.c_str());
            } else if (id >= 0 && id < kMaxRemaps && Lower(value) == "copy resourceremappedblendbufferrw") {
                remapIds[key] = id;
                object.remapCount = std::max(object.remapCount, id + 1);
            }
        }
    }
    if (const Section* remap = FindSection(sections, "commandlistremapmergedskeleton")) {
        int id = -1;
        for (const std::string& line : remap->lines) {
            std::string key, value;
            if (!KeyValue(line, &key, &value)) continue;
            if (key == "$\\wwmiv1\\blend_remap_id") id = std::atoi(value.c_str());
            if (key == "$\\wwmiv1\\vg_count" && id >= 0 && id < kMaxRemaps) object.remapVgCount[id] = std::atoi(value.c_str());
            if (key == "$\\wwmiv1\\blend_remap_bone_count" && std::atoi(value.c_str()) > 0) object.remapBoneCount = std::atoi(value.c_str());
        }
    }

    for (const Section& s : sections) {
        bool matches = false;
        std::optional<uint32_t> first, count;
        uint32_t vgOffset = 0, vgCount = 0;
        std::string remapName;
        for (const std::string& line : s.lines) {
            std::string key, value;
            if (!KeyValue(line, &key, &value)) continue;
            try {
                if (key == "hash") matches = std::stoul(value, nullptr, 16) == hash;
                if (key == "match_first_index") first = static_cast<uint32_t>(std::stoul(value));
                if (key == "match_index_count") count = static_cast<uint32_t>(std::stoul(value));
                if (key == "$\\wwmiv1\\vg_offset") vgOffset = static_cast<uint32_t>(std::stoul(value));
                if (key == "$\\wwmiv1\\vg_count") vgCount = static_cast<uint32_t>(std::stoul(value));
                if (key == "resourceblendbufferoverride") remapName = Lower(value);
            } catch (...) {
            }
        }
        if (matches && first && count) {
            int remap = -1;
            if (remapName.rfind("ref ", 0) == 0) {
                auto it = remapIds.find(Trim(remapName.substr(4)));
                if (it != remapIds.end()) remap = it->second;
            }
            DrawWalker walker{sections, vars, textureIndex, {}, {}};
            walker.Walk(s, 0);
            object.components.push_back({*first, *count, std::move(walker.draws), vgOffset, vgCount, remap});
            object.mergedSkeleton = object.mergedSkeleton || vgCount > 0;
        }
    }
    if (object.components.empty()) return std::nullopt;

    if (object.remapCount > 0) {
        ReadBufferResource(sections, "ResourceBlendRemapForwardBuffer", dir, &object.remapForward);
        ReadBufferResource(sections, "ResourceBlendRemapReverseBuffer", dir, &object.remapReverse);
        ReadBufferResource(sections, "ResourceBlendRemapVertexVGBuffer", dir, &object.remapVertexVg);
    }
    object.shapeKeys = ParseShapeKeys(sections, dir);
    for (const Section& s : sections) {
        if (s.name.rfind("textureoverride", 0) != 0) continue;
        std::optional<uint32_t> hashValue;
        int texture = -1;
        bool component = false;
        std::vector<std::pair<std::string, int>> sets;
        for (const std::string& line : s.lines) {
            std::string key, value;
            if (!KeyValue(line, &key, &value)) continue;
            if (key == "hash") {
                try {
                    hashValue = static_cast<uint32_t>(std::stoul(value, nullptr, 16));
                } catch (...) {
                }
            } else if (key == "this") {
                texture = textureIndex(Lower(value).rfind("ref ", 0) == 0 ? Trim(value.substr(4)) : value);
            } else if (key == "match_first_index" || key == "match_index_count") {  // A mesh part, not a detector.
                component = true;
            } else if (key[0] == '$' && key.find('\\') == std::string::npos && key != "$active" && key != "$object_detected" &&
                       key.rfind("$mod_", 0) != 0 && key.rfind("$merge_status", 0) != 0) {
                char* end = nullptr;
                const long n = std::strtol(value.c_str(), &end, 10);
                if (end && *end == '\0' && !value.empty()) sets.push_back({key, static_cast<int>(n)});
            }
        }
        if (hashValue && texture >= 0) object.thisByHash[*hashValue] = texture;
        if (hashValue && !component && *hashValue != hash && !sets.empty()) object.varsByHash[*hashValue] = sets;
    }
    // "ps-tN = X" names a DX11 register. On DX12 the game's tables match DX11's registers for
    // t0 to t3 (normal map, colour mask, grey mask, diffuse), but not beyond: there a ps-t6
    // line overwrote something else (a shading ramp, on Hiyuki). Past t3, a texture the mod
    // also overrides by hash ("this =") is placed where the game binds that hash instead.
    {
        std::set<int> byHash;
        for (const auto& [h, texture] : object.thisByHash) byHash.insert(texture);
        int moved = 0;
        for (ModComponent& component : object.components) {
            for (ModDraw& draw : component.draws) {
                const size_t before = draw.textures.size();
                std::erase_if(draw.textures, [&](const ModTextureBind& b) { return b.slot >= 4 && byHash.count(b.texture) != 0; });
                moved += static_cast<int>(before - draw.textures.size());
            }
        }
        if (moved) LogInfo("%s: %d ps-t4 and up lines placed by texture hash, not by DX11 register", relative.c_str(), moved);
    }
    const Section* shared = FindSection(sections, "commandlistoverridesharedresources");
    if (!shared) {
        LogError("%s: no CommandListOverrideSharedResources section", relative.c_str());
        return std::nullopt;
    }
    std::set<std::string> assigned;  // The first assignment is the unconditional one.
    for (const std::string& line : shared->lines) {
        std::string key, value;
        if (!KeyValue(line, &key, &value) || !assigned.insert(key).second) continue;
        if (Lower(value).rfind("ref ", 0) == 0) value = Trim(value.substr(4));
        bool ok = true;
        if (key == "ib") {
            ok = ReadBufferResource(sections, value, dir, &object.ib);
        } else if (key.size() == 3 && key[0] == 'v' && key[1] == 'b' && key[2] >= '0' && key[2] < '0' + kModVbSlots) {
            ok = ReadBufferResource(sections, value, dir, &object.vb[key[2] - '0']);
        }
        // ResourceShapeKeyedPosition has no file: WWMI's compute shader writes it
        // from the static positions. Until that runs here, draw those directly.
        if (!ok && key == "vb0") ok = ReadBufferResource(sections, "ResourcePositionBuffer", dir, &object.vb[0]);
        if (!ok) LogError("%s: resource %s not found", relative.c_str(), value.c_str());
    }
    if (object.ib.path.empty() || object.vb[0].path.empty()) {
        LogError("%s: no index or position buffer", relative.c_str());
        return std::nullopt;
    }
    return object;
}

}  // namespace wwmi12
