#include "map_storage.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <iomanip>
#include <locale>
#include <sstream>
#include <unordered_set>
#include <unistd.h>

namespace damz::mapedit {
namespace {

std::string EscapeJson(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '\"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

// Tiny dependency-free JSON reader focused on flat/nested entity objects.
class MiniJson {
public:
    explicit MiniJson(const std::string& text) : s_(text) {}

    void SkipWs() {
        while (pos_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[pos_]))) {
            ++pos_;
        }
    }

    bool Finished() {
        SkipWs();
        return pos_ == s_.size();
    }

    bool Consume(char ch) {
        SkipWs();
        if (pos_ < s_.size() && s_[pos_] == ch) {
            ++pos_;
            return true;
        }
        return false;
    }

    bool ReadString(std::string& out) {
        SkipWs();
        if (pos_ >= s_.size() || s_[pos_] != '\"') return false;
        ++pos_;
        out.clear();
        while (pos_ < s_.size()) {
            char c = s_[pos_++];
            if (c == '\"') return true;
            if (c == '\\' && pos_ < s_.size()) {
                char esc = s_[pos_++];
                switch (esc) {
                    case '\"': out.push_back('\"'); break;
                    case '\\': out.push_back('\\'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    default: out.push_back(esc); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool ReadNumber(double& out) {
        SkipWs();
        const char* start = s_.c_str() + pos_;
        char* end = nullptr;
        errno = 0;
        out = std::strtod(start, &end);
        if (end == start || errno == ERANGE || !std::isfinite(out)) return false;
        pos_ = static_cast<size_t>(end - s_.c_str());
        return true;
    }

    bool ReadUnsigned(uint64_t& out) {
        SkipWs();
        if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') return false;
        const char* start = s_.c_str() + pos_;
        char* end = nullptr;
        errno = 0;
        const unsigned long long value = std::strtoull(start, &end, 10);
        if (end == start || errno == ERANGE) return false;
        const size_t endPos = static_cast<size_t>(end - s_.c_str());
        if (endPos < s_.size()) {
            const char next = s_[endPos];
            if (next != ',' && next != '}' && next != ']' &&
                !std::isspace(static_cast<unsigned char>(next))) return false;
        }
        pos_ = endPos;
        out = static_cast<uint64_t>(value);
        return true;
    }

    bool ReadBool(bool& out) {
        SkipWs();
        if (s_.compare(pos_, 4, "true") == 0) {
            pos_ += 4;
            out = true;
            return true;
        }
        if (s_.compare(pos_, 5, "false") == 0) {
            pos_ += 5;
            out = false;
            return true;
        }
        return false;
    }

    void SkipValue() {
        SkipWs();
        if (pos_ >= s_.size()) return;
        const char c = s_[pos_];
        if (c == '\"') {
            std::string dummy;
            ReadString(dummy);
        } else if (c == '{') {
            ++pos_;
            while (pos_ < s_.size()) {
                SkipWs();
                if (Consume('}')) break;
                std::string k;
                if (!ReadString(k)) break;
                Consume(':');
                SkipValue();
                Consume(',');
            }
        } else if (c == '[') {
            ++pos_;
            while (pos_ < s_.size()) {
                SkipWs();
                if (Consume(']')) break;
                SkipValue();
                Consume(',');
            }
        } else {
            while (pos_ < s_.size() && s_[pos_] != ',' && s_[pos_] != '}' && s_[pos_] != ']') {
                ++pos_;
            }
        }
    }

    bool ReadVec3(Vec3& out) {
        if (!Consume('[')) return false;
        double x = 0, y = 0, z = 0;
        if (!ReadNumber(x) || !Consume(',') || !ReadNumber(y) || !Consume(',') || !ReadNumber(z)) {
            return false;
        }
        if (!Consume(']')) return false;
        out = { static_cast<float>(x), static_cast<float>(y), static_cast<float>(z) };
        return std::isfinite(out.x) && std::isfinite(out.y) && std::isfinite(out.z);
    }

    bool ReadAnim(AnimMetadata& anim) {
        if (!Consume('{')) return false;
        while (pos_ < s_.size()) {
            SkipWs();
            if (Consume('}')) return true;
            std::string k;
            if (!ReadString(k) || !Consume(':')) return false;
            if (k == "dict") ReadString(anim.dict);
            else if (k == "name") ReadString(anim.name);
            else if (k == "loop") ReadBool(anim.loop);
            else SkipValue();
            Consume(',');
        }
        return false;
    }

    bool ReadInteger(int32_t& out) {
        double value = 0.0;
        if (!ReadNumber(value) || std::floor(value) != value ||
            value < static_cast<double>(INT32_MIN) ||
            value > static_cast<double>(INT32_MAX)) return false;
        out = static_cast<int32_t>(value);
        return true;
    }

    bool ReadEntity(MapEntity& ent, int32_t defaultSlot) {
        if (!Consume('{')) return false;
        ent.key.ownerSlot = defaultSlot;
        bool haveUid = false;
        bool haveType = false;
        while (pos_ < s_.size()) {
            SkipWs();
            if (Consume('}')) return haveUid && haveType && ent.key.uid != 0;
            std::string k;
            if (!ReadString(k) || !Consume(':')) return false;

            if (k == "owner_slot") {
                int32_t value = 0;
                if (!ReadInteger(value) || value != defaultSlot) return false;
                ent.key.ownerSlot = value;
            } else if (k == "uid") {
                if (!ReadUnsigned(ent.key.uid) || ent.key.uid == 0) return false;
                haveUid = true;
            } else if (k == "type") {
                std::string type;
                if (!ReadString(type) ||
                    (type != "object" && type != "actor" && type != "vehicle")) return false;
                ent.type = EntityTypeFromString(type);
                haveType = true;
            } else if (k == "model_id") {
                if (!ReadInteger(ent.modelId) || ent.modelId < 0) return false;
            } else if (k == "label") {
                if (!ReadString(ent.label)) return false;
            } else if (k == "source") {
                if (!ReadString(ent.source)) return false;
            } else if (k == "pos") {
                if (!ReadVec3(ent.pos)) return false;
            } else if (k == "rot") {
                if (!ReadVec3(ent.rot)) return false;
            } else if (k == "scale") {
                double value = 1.0;
                if (!ReadNumber(value) || value <= 0.0 || value > 100.0) return false;
                ent.scale = static_cast<float>(value);
            } else if (k == "anim") {
                if (!ReadAnim(ent.anim)) return false;
            } else {
                SkipValue();
            }
            Consume(',');
        }
        return false;
    }

    bool ParseRoot(std::vector<MapEntity>& outEntities, int32_t defaultSlot, std::string& outCoordSpace) {
        if (!Consume('{')) return false;
        bool haveEntities = false;
        bool haveCoordSpace = false;
        while (pos_ < s_.size()) {
            SkipWs();
            if (Consume('}')) {
                if (!haveEntities || !haveCoordSpace || outCoordSpace != "world" || !Finished()) return false;
                std::unordered_set<uint64_t> seen;
                for (const MapEntity& entity : outEntities) {
                    if (!seen.insert(entity.key.uid).second) return false;
                }
                return true;
            }
            std::string k;
            if (!ReadString(k) || !Consume(':')) return false;

            if (k == "coord_space") {
                if (!ReadString(outCoordSpace)) return false;
                haveCoordSpace = true;
            } else if (k == "entities") {
                if (haveEntities || !Consume('[')) return false;
                haveEntities = true;
                while (pos_ < s_.size()) {
                    SkipWs();
                    if (Consume(']')) break;
                    MapEntity ent;
                    if (!ReadEntity(ent, defaultSlot)) return false;
                    outEntities.push_back(std::move(ent));
                    Consume(',');
                }
            } else {
                SkipValue();
            }
            Consume(',');
        }
        return false;
    }

private:
    const std::string& s_;
    size_t pos_ = 0;
};

} // namespace

std::string MakeSlotPath(const std::string& mapsDir, int32_t slot) {
    char name[64];
    std::snprintf(name, sizeof(name), "mapping_%d.json", slot);
    if (mapsDir.empty()) return name;
    if (mapsDir.back() == '/') return mapsDir + name;
    return mapsDir + "/" + name;
}

bool SaveSlotAtomic(const std::string& mapsDir, int32_t slot, const std::vector<MapEntity>& allEntities, std::string* outError) {
    const std::string targetPath = MakeSlotPath(mapsDir, slot);
    const std::string tmpPath = targetPath + ".tmp";

    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << std::setprecision(9);
    oss << "{\n";
    oss << "  \"slot\": " << slot << ",\n";
    oss << "  \"coord_space\": \"world\",\n";
    oss << "  \"entities\": [\n";

    bool first = true;
    for (const MapEntity& e : allEntities) {
        if (e.key.ownerSlot != slot) continue;
        if (!first) oss << ",\n";
        first = false;

        oss << "    {\n";
        oss << "      \"owner_slot\": " << e.key.ownerSlot << ",\n";
        oss << "      \"uid\": " << static_cast<unsigned long long>(e.key.uid) << ",\n";
        oss << "      \"type\": \"" << EntityTypeToString(e.type) << "\",\n";
        oss << "      \"model_id\": " << e.modelId << ",\n";
        oss << "      \"label\": \"" << EscapeJson(e.label) << "\",\n";
        oss << "      \"source\": \"" << EscapeJson(e.source) << "\",\n";
        oss << "      \"pos\": [" << e.pos.x << ", " << e.pos.y << ", " << e.pos.z << "],\n";
        oss << "      \"rot\": [" << e.rot.x << ", " << e.rot.y << ", " << e.rot.z << "],\n";
        oss << "      \"scale\": " << e.scale;
        if (e.type == EntityType::Actor) {
            oss << ",\n      \"anim\": { \"dict\": \"" << EscapeJson(e.anim.dict)
                << "\", \"name\": \"" << EscapeJson(e.anim.name)
                << "\", \"loop\": " << (e.anim.loop ? "true" : "false") << " }";
        }
        oss << "\n    }";
    }

    oss << "\n  ]\n}\n";
    const std::string payload = oss.str();

    FILE* f = std::fopen(tmpPath.c_str(), "wb");
    if (!f) {
        if (outError) *outError = "Failed to open tmp file: " + tmpPath;
        return false;
    }

    const size_t written = std::fwrite(payload.data(), 1, payload.size(), f);
    bool okay = written == payload.size() && std::fflush(f) == 0;
    if (okay) okay = ::fsync(::fileno(f)) == 0;
    if (std::fclose(f) != 0) okay = false;
    if (!okay) {
        std::remove(tmpPath.c_str());
        if (outError) *outError = "Failed to flush complete temporary map file";
        return false;
    }

    if (std::rename(tmpPath.c_str(), targetPath.c_str()) != 0) {
        const int error = errno;
        std::remove(tmpPath.c_str());
        if (outError) *outError = "Atomic rename failed: " + std::string(std::strerror(error));
        return false;
    }
    const int dirFd = ::open(mapsDir.c_str(), O_RDONLY | O_DIRECTORY);
    if (dirFd >= 0) {
        ::fsync(dirFd);
        ::close(dirFd);
    }
    return true;
}

bool LoadSlotIntoWorld(const std::string& mapsDir, int32_t slot, std::vector<MapEntity>& inOutEntities, uint64_t* inOutNextUid, std::string* outError) {
    const std::string path = MakeSlotPath(mapsDir, slot);
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        if (outError) *outError = "Slot file not found: " + path;
        return false;
    }

    std::string text;
    char buf[1024];
    while (size_t n = std::fread(buf, 1, sizeof(buf), f)) {
        text.append(buf, n);
        if (text.size() > 16u * 1024u * 1024u) {
            std::fclose(f);
            if (outError) *outError = "Map file exceeds 16 MiB";
            return false;
        }
    }
    const bool readOkay = !std::ferror(f);
    std::fclose(f);
    if (!readOkay) {
        if (outError) *outError = "Failed while reading map file";
        return false;
    }

    std::vector<MapEntity> parsed;
    std::string coordSpace;
    MiniJson parser(text);
    if (!parser.ParseRoot(parsed, slot, coordSpace)) {
        if (outError) *outError = "Malformed JSON in " + path;
        return false;
    }

    // Remove existing entities belonging to this slot before merging new ones
    UnloadSlotFromWorld(slot, inOutEntities);

    uint64_t maxUid = inOutNextUid ? *inOutNextUid : 1;
    for (MapEntity& ent : parsed) {
        ent.key.ownerSlot = slot;
        if (ent.key.uid >= maxUid) maxUid = ent.key.uid + 1;
        inOutEntities.push_back(std::move(ent));
    }
    if (inOutNextUid) {
        *inOutNextUid = maxUid;
    }
    return true;
}

void UnloadSlotFromWorld(int32_t slot, std::vector<MapEntity>& inOutEntities) {
    inOutEntities.erase(
        std::remove_if(inOutEntities.begin(), inOutEntities.end(),
                       [slot](const MapEntity& e) { return e.key.ownerSlot == slot; }),
        inOutEntities.end());
}

std::vector<int32_t> DiscoverSlotFiles(const std::string& mapsDir) {
    std::vector<int32_t> slots;
    DIR* dir = opendir(mapsDir.c_str());
    if (!dir) return slots;

    while (dirent* ent = readdir(dir)) {
        int32_t slot = -1;
        int consumed = 0;
        if (std::sscanf(ent->d_name, "mapping_%d.json%n", &slot, &consumed) == 1 &&
            consumed > 0 && ent->d_name[consumed] == '\0' && slot >= 0) {
            slots.push_back(slot);
        }
    }
    closedir(dir);
    std::sort(slots.begin(), slots.end());
    slots.erase(std::unique(slots.begin(), slots.end()), slots.end());
    return slots;
}

} // namespace damz::mapedit
