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

bool IsSafeAssetBasename(const std::string& name, const char* extension) {
    if (name.empty() || name.find('/') != std::string::npos ||
        name.find(char(92)) != std::string::npos || name.find("..") != std::string::npos)
        return false;
    for (unsigned char ch : name) {
        if (!(std::isalnum(ch) || ch == '_' || ch == '-' || ch == '.')) return false;
    }
    std::string lower = name;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    const std::string suffix(extension);
    return lower.size() > suffix.size() &&
           lower.compare(lower.size() - suffix.size(), suffix.size(), suffix) == 0;
}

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
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char escaped[7];
                    std::snprintf(escaped, sizeof(escaped), "\\u%04x",
                                  static_cast<unsigned char>(c));
                    out += escaped;
                } else {
                    out.push_back(c);
                }
                break;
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
        if (pos_ >= s_.size() || s_[pos_] != '"') return false;
        ++pos_;
        out.clear();
        const auto appendUtf8 = [&](uint32_t cp) {
            if (cp <= 0x7F) out.push_back(static_cast<char>(cp));
            else if (cp <= 0x7FF) {
                out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            } else if (cp <= 0xFFFF) {
                out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            } else {
                out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
        };
        const auto readHex4 = [&](uint32_t& value) {
            if (pos_ + 4 > s_.size()) return false;
            value = 0;
            for (int i = 0; i < 4; ++i) {
                const char h = s_[pos_++];
                value <<= 4;
                if (h >= '0' && h <= '9') value |= static_cast<uint32_t>(h - '0');
                else if (h >= 'a' && h <= 'f') value |= static_cast<uint32_t>(h - 'a' + 10);
                else if (h >= 'A' && h <= 'F') value |= static_cast<uint32_t>(h - 'A' + 10);
                else return false;
            }
            return true;
        };
        while (pos_ < s_.size()) {
            const unsigned char ch = static_cast<unsigned char>(s_[pos_++]);
            if (ch == '"') return true;
            if (ch < 0x20) return false;
            if (ch != '\\') {
                out.push_back(static_cast<char>(ch));
                continue;
            }
            if (pos_ >= s_.size()) return false;
            const char esc = s_[pos_++];
            switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!readHex4(cp)) return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        if (pos_ + 2 > s_.size() || s_[pos_] != '\\' || s_[pos_ + 1] != 'u') return false;
                        pos_ += 2;
                        uint32_t low = 0;
                        if (!readHex4(low) || low < 0xDC00 || low > 0xDFFF) return false;
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        return false;
                    }
                    appendUtf8(cp);
                    break;
                }
                default: return false;
            }
        }
        return false;
    }

    bool ReadNumber(double& out) {
        SkipWs();
        const size_t start = pos_;
        if (pos_ < s_.size() && s_[pos_] == '-') ++pos_;
        if (pos_ >= s_.size()) return false;

        if (s_[pos_] == '0') {
            ++pos_;
            if (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') return false;
        } else if (s_[pos_] >= '1' && s_[pos_] <= '9') {
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        } else {
            return false;
        }
        if (pos_ < s_.size() && s_[pos_] == '.') {
            ++pos_;
            const size_t fractionStart = pos_;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
            if (pos_ == fractionStart) return false;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            const size_t exponentStart = pos_;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
            if (pos_ == exponentStart) return false;
        }
        if (pos_ < s_.size()) {
            const char next = s_[pos_];
            if (next != ',' && next != ']' && next != '}' &&
                !std::isspace(static_cast<unsigned char>(next))) return false;
        }
        const std::string token = s_.substr(start, pos_ - start);
        char* end = nullptr;
        errno = 0;
        out = std::strtod(token.c_str(), &end);
        return end != token.c_str() && *end == '\0' &&
               errno != ERANGE && std::isfinite(out);
    }

    bool ReadUnsigned(uint64_t& out) {
        SkipWs();
        if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') return false;
        if (s_[pos_] == '0' && pos_ + 1 < s_.size() &&
            s_[pos_ + 1] >= '0' && s_[pos_ + 1] <= '9') return false;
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
        size_t length = 0;
        if (s_.compare(pos_, 4, "true") == 0) {
            out = true;
            length = 4;
        } else if (s_.compare(pos_, 5, "false") == 0) {
            out = false;
            length = 5;
        } else {
            return false;
        }
        const size_t end = pos_ + length;
        if (end < s_.size()) {
            const char next = s_[end];
            if (next != ',' && next != '}' && next != ']' &&
                !std::isspace(static_cast<unsigned char>(next))) return false;
        }
        pos_ = end;
        return true;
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
        bool haveModelId = false;
        bool havePos = false;
        bool haveRot = false;
        while (pos_ < s_.size()) {
            SkipWs();
            if (Consume('}')) {
                // Position and model are essential to reconstruct a live entity.
                // SA-MP simple-object IDs are virtual negative IDs and must
                // retain their stock base model plus local DFF/TXD metadata.
                const bool sampVirtualObject =
                    ent.type == EntityType::Object &&
                    ent.source == "samp_local" &&
                    ent.modelId <= -1000 && ent.modelId >= -30000 &&
                    ent.baseModelId >= 0 && ent.baseModelId < 20000 &&
                    IsSafeAssetBasename(ent.dffFile, ".dff") &&
                    IsSafeAssetBasename(ent.txdFile, ".txd");
                const bool validModelId =
                    (ent.modelId >= 0 && ent.modelId <= 100000) ||
                    sampVirtualObject;
                return haveUid && haveType && haveModelId && havePos && haveRot &&
                       ent.key.uid != 0 && validModelId;
            }
            std::string k;
            if (!ReadString(k) || !Consume(':')) return false;

            if (k == "owner_slot") {
                int32_t value = 0;
                if (!ReadInteger(value) || value != defaultSlot) return false;
                ent.key.ownerSlot = value;
            } else if (k == "uid") {
                if (haveUid || !ReadUnsigned(ent.key.uid) || ent.key.uid == 0 ||
                    ent.key.uid == UINT64_MAX) return false;
                haveUid = true;
            } else if (k == "type") {
                std::string type;
                if (haveType || !ReadString(type) ||
                    (type != "object" && type != "actor" && type != "vehicle")) return false;
                ent.type = EntityTypeFromString(type);
                haveType = true;
            } else if (k == "model_id") {
                // Negative IDs are provisionally read here; the full entity is
                // validated at the closing brace after source/base/DFF/TXD fields
                // have been parsed, so only valid SA-MP virtual objects survive.
                if (haveModelId || !ReadInteger(ent.modelId) ||
                    ent.modelId < -30000 || ent.modelId > 100000) return false;
                haveModelId = true;
            } else if (k == "label") {
                if (!ReadString(ent.label)) return false;
            } else if (k == "source") {
                if (!ReadString(ent.source)) return false;
            } else if (k == "base_model_id") {
                if (!ReadInteger(ent.baseModelId) ||
                    ent.baseModelId < 0 || ent.baseModelId >= 20000) return false;
            } else if (k == "dff_file") {
                if (!ReadString(ent.dffFile)) return false;
            } else if (k == "txd_file") {
                if (!ReadString(ent.txdFile)) return false;
            } else if (k == "pos") {
                if (havePos || !ReadVec3(ent.pos)) return false;
                havePos = true;
            } else if (k == "rot") {
                if (haveRot || !ReadVec3(ent.rot)) return false;
                haveRot = true;
            } else if (k == "scale") {
                double value = 1.0;
                if (!ReadNumber(value) || value <= 0.0 || value > 100.0) return false;
                ent.scale = static_cast<float>(value);
            } else if (k == "axis_scale") {
                Vec3 value { 1.0f, 1.0f, 1.0f };
                if (!ReadVec3(value) ||
                    value.x < 0.1f || value.x > 10.0f ||
                    value.y < 0.1f || value.y > 10.0f ||
                    value.z < 0.1f || value.z > 10.0f) return false;
                ent.axisScale = value;
            } else if (k == "anim") {
                // Legacy actor animation metadata is consumed but never applied.
                SkipValue();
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
                    if (ent.type != EntityType::LegacyActor)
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


std::string JoinPath(const std::string& dir, const std::string& name) {
    if (dir.empty()) return name;
    return dir.back() == '/' ? dir + name : dir + "/" + name;
}

std::string LowerAscii(std::string value) {
    for (char& c : value) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return value;
}

bool HasJsonExtension(const std::string& filename) {
    return filename.size() > 5 &&
           LowerAscii(filename.substr(filename.size() - 5)) == ".json";
}

bool ReadHeaderText(const std::string& path, std::string& out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    char buffer[4096];
    const size_t count = std::fread(buffer, 1, sizeof(buffer) - 1, f);
    const bool okay = !std::ferror(f);
    std::fclose(f);
    if (!okay) return false;
    buffer[count] = '\0';
    out.assign(buffer, count);
    return true;
}

bool ExtractHeaderSlot(const std::string& text, int32_t& slot) {
    const size_t key = text.find("\"slot\"");
    if (key == std::string::npos) return false;
    const size_t colon = text.find(':', key + 6);
    if (colon == std::string::npos) return false;
    const char* begin = text.c_str() + colon + 1;
    while (*begin && std::isspace(static_cast<unsigned char>(*begin))) ++begin;
    char* end = nullptr;
    errno = 0;
    const long value = std::strtol(begin, &end, 10);
    if (end == begin || errno == ERANGE || value < 0 || value > INT32_MAX) return false;
    slot = static_cast<int32_t>(value);
    return true;
}

bool ExtractHeaderName(const std::string& text, std::string& name) {
    const size_t key = text.find("\"name\"");
    if (key == std::string::npos) return false;
    const size_t colon = text.find(':', key + 6);
    if (colon == std::string::npos) return false;
    size_t pos = colon + 1;
    while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) ++pos;
    if (pos >= text.size() || text[pos++] != '"') return false;
    name.clear();
    while (pos < text.size()) {
        const char ch = text[pos++];
        if (ch == '"') return true;
        if (ch == '\\' && pos < text.size()) {
            const char escaped = text[pos++];
            if (escaped == 'n') name.push_back('\n');
            else if (escaped == 'r') name.push_back('\r');
            else if (escaped == 't') name.push_back('\t');
            else name.push_back(escaped);
        } else {
            name.push_back(ch);
        }
    }
    return false;
}

bool LegacySlotFromFilename(const char* filename, int32_t& slot) {
    int consumed = 0;
    return std::sscanf(filename, "mapping_%d.json%n", &slot, &consumed) == 1 &&
           consumed > 0 && filename[consumed] == '\0' && slot >= 0;
}

bool ResolveSlotFile(const std::string& mapsDir, int32_t slot,
                     std::string& outPath, std::string* outName = nullptr) {
    DIR* dir = opendir(mapsDir.c_str());
    if (!dir) return false;
    bool found = false;
    while (dirent* ent = readdir(dir)) {
        const std::string filename(ent->d_name);
        if (!HasJsonExtension(filename)) continue;
        int32_t candidateSlot = -1;
        std::string candidateName;
        const std::string candidatePath = JoinPath(mapsDir, filename);
        if (LegacySlotFromFilename(ent->d_name, candidateSlot)) {
            candidateName = filename.substr(0, filename.size() - 5);
        } else {
            std::string header;
            if (!ReadHeaderText(candidatePath, header) || !ExtractHeaderSlot(header, candidateSlot)) continue;
            ExtractHeaderName(header, candidateName);
            if (candidateName.empty()) candidateName = filename.substr(0, filename.size() - 5);
        }
        if (candidateSlot == slot) {
            outPath = candidatePath;
            if (outName) *outName = candidateName;
            found = true;
            break;
        }
    }
    closedir(dir);
    return found;
}

bool WriteSlotFileAtomic(const std::string& targetPath, const std::string& mapsDir,
                         int32_t slot, const std::string& mappingName,
                         const std::vector<MapEntity>& allEntities,
                         bool failIfExists, std::string* outError) {
    if (failIfExists && ::access(targetPath.c_str(), F_OK) == 0) {
        if (outError) *outError = "Nama mapping sudah digunakan";
        return false;
    }
    const std::string tmpPath = targetPath + ".tmp";
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << std::setprecision(9);
    oss << "{\n";
    oss << "  \"slot\": " << slot << ",\n";
    if (!mappingName.empty()) {
        oss << "  \"name\": \"" << EscapeJson(mappingName) << "\",\n";
    }
    oss << "  \"coord_space\": \"world\",\n";
    oss << "  \"entities\": [\n";

    bool first = true;
    for (const MapEntity& e : allEntities) {
        if (e.key.ownerSlot != slot ||
            (e.type != EntityType::Object && e.type != EntityType::Vehicle)) continue;
        if (!first) oss << ",\n";
        first = false;
        oss << "    {\n";
        oss << "      \"owner_slot\": " << e.key.ownerSlot << ",\n";
        oss << "      \"uid\": " << static_cast<unsigned long long>(e.key.uid) << ",\n";
        oss << "      \"type\": \"" << EntityTypeToString(e.type) << "\",\n";
        oss << "      \"model_id\": " << e.modelId << ",\n";
        oss << "      \"label\": \"" << EscapeJson(e.label) << "\",\n";
        oss << "      \"source\": \"" << EscapeJson(e.source) << "\",\n";
        if (e.source == "samp_local" && e.modelId < 0) {
            oss << "      \"base_model_id\": " << e.baseModelId << ",\n";
            oss << "      \"dff_file\": \"" << EscapeJson(e.dffFile) << "\",\n";
            oss << "      \"txd_file\": \"" << EscapeJson(e.txdFile) << "\",\n";
        }
        oss << "      \"pos\": [" << e.pos.x << ", " << e.pos.y << ", " << e.pos.z << "],\n";
        oss << "      \"rot\": [" << e.rot.x << ", " << e.rot.y << ", " << e.rot.z << "],\n";
        oss << "      \"scale\": " << e.scale << ",\n";
        oss << "      \"axis_scale\": [" << e.axisScale.x << ", "
            << e.axisScale.y << ", " << e.axisScale.z << "]";
        oss << "\n    }";
    }
    oss << "\n  ]\n}\n";
    const std::string payload = oss.str();

    // Creating a new named mapping must not depend on hard links or rename().
    // Android's emulated shared storage can reject those operations even when
    // ordinary file creation is allowed. O_EXCL reserves the final name safely.
    if (failIfExists) {
        errno = 0;
        const int fd = ::open(targetPath.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0664);
        if (fd < 0) {
            const int error = errno;
            if (outError) {
                *outError = (error == EEXIST)
                    ? "Nama mapping sudah digunakan"
                    : "Gagal membuat file mapping '" + targetPath + "': " +
                      std::string(std::strerror(error)) + " (errno " +
                      std::to_string(error) + ")";
            }
            return false;
        }

        size_t offset = 0;
        int writeError = 0;
        while (offset < payload.size()) {
            errno = 0;
            const ssize_t count = ::write(fd, payload.data() + offset,
                                          payload.size() - offset);
            if (count < 0) {
                if (errno == EINTR) continue;
                writeError = errno ? errno : EIO;
                break;
            }
            if (count == 0) {
                writeError = EIO;
                break;
            }
            offset += static_cast<size_t>(count);
        }

        if (writeError == 0) {
            errno = 0;
            if (::fsync(fd) != 0) writeError = errno ? errno : EIO;
        }
        errno = 0;
        const int closeResult = ::close(fd);
        const int closeError = errno;
        if (writeError == 0 && closeResult != 0)
            writeError = closeError ? closeError : EIO;

        if (writeError != 0) {
            ::unlink(targetPath.c_str());
            if (outError) {
                *outError = "Gagal menulis file mapping '" + targetPath + "': " +
                    std::string(std::strerror(writeError)) + " (errno " +
                    std::to_string(writeError) + ")";
            }
            return false;
        }

        const int dirFd = ::open(mapsDir.c_str(), O_RDONLY | O_DIRECTORY);
        if (dirFd >= 0) {
            ::fsync(dirFd);
            ::close(dirFd);
        }
        return true;
    }

    errno = 0;
    FILE* f = std::fopen(tmpPath.c_str(), "wb");
    if (!f) {
        const int openError = errno;
        if (outError) *outError = "Gagal membuka file sementara '" + tmpPath +
            "': " + std::string(std::strerror(openError)) +
            " (errno " + std::to_string(openError) + ")";
        return false;
    }
    const size_t written = std::fwrite(payload.data(), 1, payload.size(), f);
    bool okay = written == payload.size() && std::fflush(f) == 0;
    if (okay) okay = ::fsync(::fileno(f)) == 0;
    if (std::fclose(f) != 0) okay = false;
    if (!okay) {
        std::remove(tmpPath.c_str());
        if (outError) *outError = "Gagal menyelesaikan penulisan file mapping sementara";
        return false;
    }

    if (::rename(tmpPath.c_str(), targetPath.c_str()) != 0) {
        const int error = errno;
        std::remove(tmpPath.c_str());
        if (outError) *outError = "Gagal mengganti file mapping: " + std::string(std::strerror(error));
        return false;
    }

    const int dirFd = ::open(mapsDir.c_str(), O_RDONLY | O_DIRECTORY);
    if (dirFd >= 0) {
        ::fsync(dirFd);
        ::close(dirFd);
    }
    return true;
}

} // namespace

std::string MakeSlotPath(const std::string& mapsDir, int32_t slot) {
    char name[64];
    std::snprintf(name, sizeof(name), "mapping_%d.json", slot);
    if (mapsDir.empty()) return name;
    if (mapsDir.back() == '/') return mapsDir + name;
    return mapsDir + "/" + name;
}


std::string SanitizeMappingName(const std::string& requestedName) {
    std::string input = requestedName;
    const auto isSpace = [](unsigned char c) { return std::isspace(c) != 0; };
    while (!input.empty() && isSpace(static_cast<unsigned char>(input.front()))) input.erase(input.begin());
    while (!input.empty() && isSpace(static_cast<unsigned char>(input.back()))) input.pop_back();
    if (input.size() >= 5 && LowerAscii(input.substr(input.size() - 5)) == ".json") {
        input.resize(input.size() - 5);
    }

    std::string out;
    out.reserve(std::min<size_t>(input.size(), 64));
    bool previousUnderscore = false;
    for (size_t i = 0; i < input.size(); ++i) {
        const unsigned char byte = static_cast<unsigned char>(input[i]);
        char c = static_cast<char>(byte);
        if (byte < 32 || c == '/' || c == '\\' || c == ':' || c == '*' ||
            c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            c = '_';
        } else if (std::isspace(byte)) {
            // Keep the separating space in an automatically-generated " (N)" suffix.
            bool numericSuffixSpace = (i + 2 < input.size() && input[i + 1] == '(' &&
                                       input.back() == ')');
            if (numericSuffixSpace) {
                const size_t close = input.find(')', i + 2);
                numericSuffixSpace = close == input.size() - 1 && close > i + 2;
                for (size_t n = i + 2; numericSuffixSpace && n < close; ++n) {
                    numericSuffixSpace = input[n] >= '0' && input[n] <= '9';
                }
            }
            c = numericSuffixSpace ? ' ' : '_';
        }
        if (c == '_' && previousUnderscore) continue;
        out.push_back(c);
        previousUnderscore = c == '_';
        if (out.size() >= 64) break;
    }
    while (!out.empty() && (out.back() == '_' || out.back() == '.' || out.back() == ' ')) out.pop_back();
    while (!out.empty() && (out.front() == '_' || out.front() == '.')) out.erase(out.begin());
    return out;
}

std::string MakeNamedSlotPath(const std::string& mapsDir, const std::string& mappingName) {
    const std::string safeName = SanitizeMappingName(mappingName);
    if (safeName.empty()) return {};
    return JoinPath(mapsDir, safeName + ".json");
}

bool MappingNameExists(const std::string& mapsDir, const std::string& mappingName) {
    const std::string safeName = SanitizeMappingName(mappingName);
    if (safeName.empty()) return false;
    const std::string target = LowerAscii(safeName + ".json");
    DIR* dir = opendir(mapsDir.c_str());
    if (!dir) return false;
    bool exists = false;
    while (dirent* ent = readdir(dir)) {
        const std::string filename(ent->d_name);
        if (!HasJsonExtension(filename)) continue;
        if (LowerAscii(filename) == target) {
            exists = true;
            break;
        }
    }
    closedir(dir);
    return exists;
}

std::string SuggestAvailableMappingName(const std::string& mapsDir, const std::string& requestedName) {
    const std::string base = SanitizeMappingName(requestedName);
    if (base.empty()) return {};
    if (!MappingNameExists(mapsDir, base)) return base;
    for (uint32_t suffix = 1; suffix < 100000; ++suffix) {
        const std::string suffixText = " (" + std::to_string(suffix) + ")";
        std::string candidateBase = base;
        const size_t maxBaseLength = 64 > suffixText.size() ? 64 - suffixText.size() : 1;
        if (candidateBase.size() > maxBaseLength) candidateBase.resize(maxBaseLength);
        while (!candidateBase.empty() && candidateBase.back() == '_') candidateBase.pop_back();
        if (candidateBase.empty()) candidateBase = "Map";
        const std::string candidate = candidateBase + suffixText;
        if (!MappingNameExists(mapsDir, candidate)) return candidate;
    }
    return {};
}

bool GetSlotFileInfo(const std::string& mapsDir, int32_t slot,
                     std::string& outFilename, std::string& outMappingName) {
    std::string path;
    if (!ResolveSlotFile(mapsDir, slot, path, &outMappingName)) return false;
    const size_t slash = path.find_last_of('/');
    outFilename = slash == std::string::npos ? path : path.substr(slash + 1);
    return true;
}

bool SaveNamedSlotAtomic(const std::string& mapsDir, int32_t slot,
                         const std::string& mappingName,
                         const std::vector<MapEntity>& allEntities,
                         std::string* outError) {
    const std::string safeName = SanitizeMappingName(mappingName);
    if (safeName.empty()) {
        if (outError) *outError = "Nama mapping tidak valid";
        return false;
    }
    if (MappingNameExists(mapsDir, safeName)) {
        if (outError) *outError = "Nama mapping sudah digunakan";
        return false;
    }
    const std::string targetPath = MakeNamedSlotPath(mapsDir, safeName);
    return WriteSlotFileAtomic(targetPath, mapsDir, slot, safeName, allEntities, true, outError);
}

bool SaveSlotAtomic(const std::string& mapsDir, int32_t slot,
                    const std::vector<MapEntity>& allEntities, std::string* outError) {
    std::string targetPath;
    std::string mappingName;
    if (!ResolveSlotFile(mapsDir, slot, targetPath, &mappingName)) {
        targetPath = MakeSlotPath(mapsDir, slot);
        mappingName.clear();
    }
    return WriteSlotFileAtomic(targetPath, mapsDir, slot, mappingName, allEntities, false, outError);
}

bool GetSlotEntityCount(const std::string& mapsDir, int32_t slot,
                       size_t& outCount, std::string* outError) {
    if (outError) outError->clear();
    outCount = 0;

    std::string path;
    std::string ignoredName;
    if (!ResolveSlotFile(mapsDir, slot, path, &ignoredName))
        path = MakeSlotPath(mapsDir, slot);

    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        if (outError) *outError = "File slot tidak ditemukan: " + path;
        return false;
    }

    std::string text;
    char buffer[1024];
    while (size_t n = std::fread(buffer, 1, sizeof(buffer), f)) {
        text.append(buffer, n);
        if (text.size() > 16u * 1024u * 1024u) {
            std::fclose(f);
            if (outError) *outError = "Ukuran file mapping melebihi 16 MiB";
            return false;
        }
    }
    const bool readOkay = !std::ferror(f);
    std::fclose(f);
    if (!readOkay) {
        if (outError) *outError = "Gagal membaca file mapping";
        return false;
    }

    std::vector<MapEntity> parsed;
    std::string coordSpace;
    MiniJson parser(text);
    if (!parser.ParseRoot(parsed, slot, coordSpace)) {
        if (outError) *outError = "JSON mapping rusak: " + path;
        return false;
    }

    outCount = parsed.size();
    return true;
}

bool LoadSlotIntoWorld(const std::string& mapsDir, int32_t slot, std::vector<MapEntity>& inOutEntities, uint64_t* inOutNextUid, std::string* outError) {
    std::string path;
    std::string ignoredName;
    if (!ResolveSlotFile(mapsDir, slot, path, &ignoredName)) path = MakeSlotPath(mapsDir, slot);
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        if (outError) *outError = "File slot tidak ditemukan: " + path;
        return false;
    }

    std::string text;
    char buf[1024];
    while (size_t n = std::fread(buf, 1, sizeof(buf), f)) {
        text.append(buf, n);
        if (text.size() > 16u * 1024u * 1024u) {
            std::fclose(f);
            if (outError) *outError = "Ukuran file mapping melebihi 16 MiB";
            return false;
        }
    }
    const bool readOkay = !std::ferror(f);
    std::fclose(f);
    if (!readOkay) {
        if (outError) *outError = "Gagal membaca file mapping";
        return false;
    }

    std::vector<MapEntity> parsed;
    std::string coordSpace;
    MiniJson parser(text);
    if (!parser.ParseRoot(parsed, slot, coordSpace)) {
        if (outError) *outError = "JSON mapping rusak: " + path;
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
        const std::string filename(ent->d_name);
        if (!HasJsonExtension(filename)) continue;
        int32_t slot = -1;
        if (!LegacySlotFromFilename(ent->d_name, slot)) {
            std::string header;
            if (!ReadHeaderText(JoinPath(mapsDir, filename), header) ||
                !ExtractHeaderSlot(header, slot)) continue;
        }
        if (slot >= 0) slots.push_back(slot);
    }
    closedir(dir);
    std::sort(slots.begin(), slots.end());
    slots.erase(std::unique(slots.begin(), slots.end()), slots.end());
    return slots;
}

} // namespace damz::mapedit
