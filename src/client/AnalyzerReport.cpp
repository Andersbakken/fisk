/* This file is part of Fisk.

   Fisk is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.

   Fisk is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with Fisk.  If not, see <http://www.gnu.org/licenses/>. */

#include "AnalyzerReport.h"
#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <sys/stat.h>
#include <unordered_map>

namespace AnalyzerReport {

namespace {

bool isSpace(char ch)
{
    return ch == ' ' || ch == '\t';
}

bool isDigit(char ch)
{
    return ch >= '0' && ch <= '9';
}

// Parses the body of a line marker, the part after the '#':
//   # 12 "file.h" 1 3       (GNU line marker, what clang -E and gcc -E emit)
//   #line 12 "file.h"
//   #line 12
// Leaves *file empty when the marker names no file.
bool parseLineMarker(const char *pos, const char *end, size_t *line, std::string *file)
{
    while (pos < end && isSpace(*pos))
        ++pos;
    if (end - pos >= 4 && !strncmp(pos, "line", 4)) {
        pos += 4;
        if (pos >= end || !isSpace(*pos))
            return false;
        while (pos < end && isSpace(*pos))
            ++pos;
    }
    if (pos >= end || !isDigit(*pos))
        return false;
    size_t value = 0;
    while (pos < end && isDigit(*pos)) {
        value = value * 10 + static_cast<size_t>(*pos - '0');
        ++pos;
    }
    *line = value;
    file->clear();
    while (pos < end && isSpace(*pos))
        ++pos;
    if (pos >= end || *pos != '"')
        return pos >= end || *pos == '\r';
    ++pos;
    while (pos < end && *pos != '"') {
        if (*pos == '\\' && pos + 1 < end) {
            ++pos;
            if (*pos >= '0' && *pos <= '7') {
                // gcc writes unprintable characters as octal escapes.
                int ch = 0;
                for (int i = 0; i < 3 && pos < end && *pos >= '0' && *pos <= '7'; ++i, ++pos) {
                    ch = ch * 8 + (*pos - '0');
                }
                file->push_back(static_cast<char>(ch));
                continue;
            }
        }
        file->push_back(*pos++);
    }
    return pos < end;
}

std::string basename(const std::string &path)
{
    const size_t slash = path.rfind('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string xmlEscape(const std::string &str)
{
    std::string ret;
    ret.reserve(str.size());
    for (char ch : str) {
        switch (ch) {
            case '&':
                ret += "&amp;";
                break;
            case '<':
                ret += "&lt;";
                break;
            case '>':
                ret += "&gt;";
                break;
            case '\'':
                ret += "&apos;";
                break;
            case '"':
                ret += "&quot;";
                break;
            default:
                ret += ch;
                break;
        }
    }
    return ret;
}

std::string xmlUnescape(const std::string &str)
{
    static const std::pair<const char *, char> entities[] = { { "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' }, { "&apos;", '\'' }, { "&quot;", '"' } };
    std::string ret;
    ret.reserve(str.size());
    for (size_t i = 0; i < str.size();) {
        bool matched = false;
        if (str[i] == '&') {
            for (const auto &entity : entities) {
                const size_t len = strlen(entity.first);
                if (!str.compare(i, len, entity.first)) {
                    ret += entity.second;
                    i += len;
                    matched = true;
                    break;
                }
            }
        }
        if (!matched)
            ret += str[i++];
    }
    return ret;
}

// File names in the order a report first refers to them.
class FileTable
{
public:
    size_t intern(const std::string &name)
    {
        const auto it = mIndexes.find(name);
        if (it != mIndexes.end())
            return it->second;
        mNames.push_back(name);
        mIndexes[name] = mNames.size() - 1;
        return mNames.size() - 1;
    }

    const std::vector<std::string> &names() const { return mNames; }

private:
    std::vector<std::string> mNames;
    std::unordered_map<std::string, size_t> mIndexes;
};

// Reads the decimal number at pos, advancing pos past it.
bool readNumber(const std::string &str, size_t *pos, long long *value)
{
    size_t p = *pos;
    bool negative = false;
    if (p < str.size() && str[p] == '-') {
        negative = true;
        ++p;
    }
    if (p >= str.size() || !isDigit(str[p]))
        return false;
    long long v = 0;
    while (p < str.size() && isDigit(str[p])) {
        v = v * 10 + (str[p] - '0');
        ++p;
    }
    *value = negative ? -v : v;
    *pos = p;
    return true;
}

// Consumes literal at pos, skipping whitespace in front of it first.
bool expect(const std::string &str, size_t *pos, const char *literal)
{
    size_t p = *pos;
    while (p < str.size() && (isSpace(str[p]) || str[p] == '\n' || str[p] == '\r'))
        ++p;
    const size_t len = strlen(literal);
    if (str.compare(p, len, literal))
        return false;
    *pos = p + len;
    return true;
}

bool readIntegerElement(const std::string &str, size_t *pos, long long *value)
{
    return expect(str, pos, "<integer>") && readNumber(str, pos, value) && expect(str, pos, "</integer>");
}

std::string percentEncode(const std::string &path)
{
    static const char hex[] = "0123456789ABCDEF";
    std::string ret;
    for (unsigned char ch : path) {
        // The characters clang's sarif writer leaves alone in a path.
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || isDigit(static_cast<char>(ch)) || (ch && strchr("/-._~:@!$&'()*+,;=", ch))) {
            ret += static_cast<char>(ch);
        } else {
            ret += '%';
            ret += hex[ch >> 4];
            ret += hex[ch & 0xf];
        }
    }
    return ret;
}

std::string percentDecode(const std::string &str)
{
    auto value = [](char ch) -> int {
        if (ch >= '0' && ch <= '9')
            return ch - '0';
        if (ch >= 'a' && ch <= 'f')
            return ch - 'a' + 10;
        if (ch >= 'A' && ch <= 'F')
            return ch - 'A' + 10;
        return -1;
    };
    std::string ret;
    for (size_t i = 0; i < str.size(); ++i) {
        if (str[i] == '%' && i + 2 < str.size() && value(str[i + 1]) >= 0 && value(str[i + 2]) >= 0) {
            ret += static_cast<char>(value(str[i + 1]) * 16 + value(str[i + 2]));
            i += 2;
        } else {
            ret += str[i];
        }
    }
    return ret;
}

// clang names sarif artifacts by their real path; the files are on this
// machine, so resolve them the same way. Failing that, make it absolute.
std::string absolutePath(const std::string &path, const std::string &cwd)
{
    {
        const std::string full = !path.empty() && path[0] != '/' && !cwd.empty() ? cwd + '/' + path : path;
        char resolved[PATH_MAX];
        if (::realpath(full.c_str(), resolved))
            return resolved;
    }
    if (!path.empty() && path[0] == '/')
        return path;
    std::string relative = path;
    while (!relative.compare(0, 2, "./"))
        relative.erase(0, 2);
    if (cwd.empty())
        return relative;
    return cwd.back() == '/' ? cwd + relative : cwd + '/' + relative;
}

} // namespace

LineMap LineMap::create(const unsigned char *data, size_t size)
{
    LineMap ret;
    std::unordered_map<std::string, uint32_t> fileIndexes;
    const char *pos = reinterpret_cast<const char *>(data);
    const char *const end = pos + size;
    size_t physicalLine = 1;
    std::string file;
    while (pos < end) {
        const char *eol = static_cast<const char *>(memchr(pos, '\n', static_cast<size_t>(end - pos)));
        if (!eol)
            eol = end;
        const char *p = pos;
        while (p < eol && isSpace(*p))
            ++p;
        size_t line;
        if (p < eol && *p == '#' && parseLineMarker(p + 1, eol, &line, &file)) {
            uint32_t index;
            if (file.empty()) {
                if (ret.mEntries.empty()) {
                    // A #line with no file before any file is named; nothing to
                    // attribute it to.
                    pos = eol + 1;
                    ++physicalLine;
                    continue;
                }
                index = ret.mEntries.back().file;
            } else {
                const auto it = fileIndexes.find(file);
                if (it != fileIndexes.end()) {
                    index = it->second;
                } else {
                    index = static_cast<uint32_t>(ret.mFiles.size());
                    ret.mFiles.push_back(file);
                    fileIndexes[file] = index;
                }
            }
            if (!ret.mEntries.empty() && ret.mEntries.back().physicalLine == physicalLine + 1) {
                ret.mEntries.back() = Entry { physicalLine + 1, index, line };
            } else {
                ret.mEntries.push_back(Entry { physicalLine + 1, index, line });
            }
        }
        pos = eol + 1;
        ++physicalLine;
    }
    return ret;
}

bool LineMap::map(size_t physicalLine, std::string *file, size_t *line, uint32_t *order, bool strict) const
{
    auto it = std::upper_bound(mEntries.begin(), mEntries.end(), physicalLine, [](size_t value, const Entry &entry) {
        return value < entry.physicalLine;
    });
    if (it == mEntries.begin())
        return false;
    const auto next = it;
    --it;
    if (strict && next != mEntries.end() && next->file == it->file && it->line + (physicalLine - it->physicalLine) >= next->line &&
        next->line >= it->line) {
        return false;
    }
    *file = mFiles[it->file];
    *line = it->line + (physicalLine - it->physicalLine);
    if (order)
        *order = it->file;
    return true;
}

std::string fixMessages(const std::string &text, const LineMap &map)
{
    static const char needle[] = " line ";
    std::string ret;
    size_t pos = 0;
    for (size_t found = text.find(needle); found != std::string::npos; found = text.find(needle, found + 1)) {
        if (found < 3)
            continue;
        const std::string preposition = text.substr(found - 3, 3);
        if (preposition != " on" && preposition != " at" && preposition != " to")
            continue;
        size_t digits = found + strlen(needle);
        size_t end = digits;
        long long physicalLine;
        if (!readNumber(text, &end, &physicalLine) || physicalLine <= 0 || text[digits] == '-')
            continue;
        std::string file;
        size_t line;
        if (!map.map(static_cast<size_t>(physicalLine), &file, &line))
            continue;
        ret.append(text, pos, digits - pos);
        ret += std::to_string(line);
        pos = end;
    }
    if (!pos)
        return text;
    ret.append(text, pos, std::string::npos);
    return ret;
}

bool rewritePlist(const std::string &in, const LineMap &map, const std::string &sourceBasename, std::string *out, std::string *error)
{
    // The files array comes after the diagnostics that index into it.
    const size_t filesKey = in.rfind("<key>files</key>");
    if (filesKey == std::string::npos) {
        *error = "no files array in plist";
        return false;
    }
    size_t pos = filesKey + strlen("<key>files</key>");
    if (!expect(in, &pos, "<array>")) {
        *error = "malformed files array in plist";
        return false;
    }
    std::vector<std::string> oldFiles;
    while (expect(in, &pos, "<string>")) {
        const size_t close = in.find("</string>", pos);
        if (close == std::string::npos) {
            *error = "unterminated file name in plist";
            return false;
        }
        oldFiles.push_back(xmlUnescape(in.substr(pos, close - pos)));
        pos = close + strlen("</string>");
    }
    if (!expect(in, &pos, "</array>")) {
        *error = "malformed files array in plist";
        return false;
    }
    const size_t filesEnd = pos;

    std::vector<bool> isBuffer(oldFiles.size());
    for (size_t i = 0; i < oldFiles.size(); ++i) {
        isBuffer[i] = basename(oldFiles[i]) == sourceBasename;
    }

    FileTable files;
    // Maps a location in the old report to one in the new.
    auto mapLocation = [&](long long oldFile, long long oldLine, size_t *newFile, long long *newLine) -> bool {
        if (oldFile < 0 || static_cast<size_t>(oldFile) >= oldFiles.size())
            return false;
        std::string name;
        size_t line;
        if (isBuffer[oldFile] && oldLine > 0 && map.map(static_cast<size_t>(oldLine), &name, &line)) {
            *newFile = files.intern(name);
            *newLine = static_cast<long long>(line);
        } else {
            *newFile = files.intern(oldFiles[oldFile]);
            *newLine = oldLine;
        }
        return true;
    };

    static const char lineKey[] = "<key>line</key>";
    static const char executedKey[] = "<key>ExecutedLines</key>";
    static const char offsetKey[] = "<key>issue_hash_function_offset</key>";
    static const char locationKey[] = "<key>location</key>";

    std::string result;
    result.reserve(in.size());
    pos = 0;
    // Next occurrence of each key at or after pos; refreshed only once passed,
    // so the scan stays linear however the keys are interleaved.
    size_t nextLine = 0, nextExecuted = 0, nextOffset = 0;
    auto refresh = [&in, &pos](size_t *next, const char *key) {
        if (*next != std::string::npos && *next < pos)
            *next = in.find(key, pos);
    };
    nextLine = in.find(lineKey);
    nextExecuted = in.find(executedKey);
    nextOffset = in.find(offsetKey);
    while (pos < filesKey) {
        refresh(&nextLine, lineKey);
        refresh(&nextExecuted, executedKey);
        refresh(&nextOffset, offsetKey);
        const size_t next = std::min({ nextLine, nextExecuted, nextOffset });
        if (next >= filesKey) {
            break;
        }
        result.append(in, pos, next - pos);

        if (next == nextOffset) {
            // <key>issue_hash_function_offset</key><string>N</string> is the
            // report's line minus the line its function starts on, counted in
            // buffer lines. Line markers inside the function (rewrite-includes
            // adds some around conditionals) make that differ from the count in
            // the real file, so redo it with mapped lines. The report's own
            // location follows a little later in the same diagnostic.
            size_t p = next + strlen(offsetKey);
            long long offset;
            if (!expect(in, &p, "<string>") || !readNumber(in, &p, &offset) || !expect(in, &p, "</string>")) {
                *error = "malformed issue_hash_function_offset in plist";
                return false;
            }
            long long newOffset = offset;
            size_t l = in.find(locationKey, p);
            long long line, col, file;
            if (l != std::string::npos && l < filesKey) {
                l += strlen(locationKey);
                if (expect(in, &l, "<dict>") && expect(in, &l, lineKey) && readIntegerElement(in, &l, &line) && expect(in, &l, "<key>col</key>") &&
                    readIntegerElement(in, &l, &col) && expect(in, &l, "<key>file</key>") && readIntegerElement(in, &l, &file) && file >= 0 &&
                    static_cast<size_t>(file) < oldFiles.size() && isBuffer[file] && line - offset > 0) {
                    std::string reportFile, startFile;
                    size_t reportLine, startLine;
                    if (map.map(static_cast<size_t>(line), &reportFile, &reportLine) &&
                        map.map(static_cast<size_t>(line - offset), &startFile, &startLine) && reportFile == startFile) {
                        newOffset = static_cast<long long>(reportLine) - static_cast<long long>(startLine);
                    }
                }
            }
            result += offsetKey;
            result += "<string>" + std::to_string(newOffset) + "</string>";
            pos = p;
            continue;
        }

        if (next == nextLine) {
            // <key>line</key><integer>L</integer>
            // <key>col</key><integer>C</integer>
            // <key>file</key><integer>F</integer>
            size_t p = next + strlen(lineKey);
            long long line, col, file;
            if (!readIntegerElement(in, &p, &line)) {
                *error = "malformed line in plist";
                return false;
            }
            const size_t colStart = p;
            if (!expect(in, &p, "<key>col</key>") || !readIntegerElement(in, &p, &col)) {
                *error = "malformed col in plist";
                return false;
            }
            const size_t colEnd = p;
            if (!expect(in, &p, "<key>file</key>") || !readIntegerElement(in, &p, &file)) {
                *error = "malformed file in plist";
                return false;
            }
            size_t newFile;
            long long newLine;
            if (!mapLocation(file, line, &newFile, &newLine)) {
                *error = "file index out of range in plist";
                return false;
            }
            // Columns carry over: the preprocessed source keeps each line intact.
            result += lineKey;
            result += "<integer>" + std::to_string(newLine) + "</integer>";
            result.append(in, colStart, colEnd - colStart);
            const size_t fileKey = in.find("<key>file</key>", colEnd);
            result.append(in, colEnd, fileKey - colEnd);
            result += "<key>file</key><integer>" + std::to_string(newFile) + "</integer>";
            pos = p;
            continue;
        }

        // <key>ExecutedLines</key>
        // <dict>
        //  <key>F</key>
        //  <array>
        //   <integer>L</integer>...
        //  </array>...
        // </dict>
        size_t p = next + strlen(executedKey);
        if (!expect(in, &p, "<dict>")) {
            *error = "malformed ExecutedLines in plist";
            return false;
        }
        // clang emits these keyed by file ID, in file ID order, which is the
        // order the files were entered in. Group by that order rather than by
        // the new file index so a file seen here for the first time gets the
        // index a local run would have given it.
        std::map<std::pair<uint32_t, std::string>, std::set<long long>> executed;
        while (expect(in, &p, "<key>")) {
            long long file;
            if (!readNumber(in, &p, &file) || !expect(in, &p, "</key>") || !expect(in, &p, "<array>")) {
                *error = "malformed ExecutedLines entry in plist";
                return false;
            }
            if (file < 0 || static_cast<size_t>(file) >= oldFiles.size()) {
                *error = "file index out of range in ExecutedLines";
                return false;
            }
            long long line;
            while (readIntegerElement(in, &p, &line)) {
                std::string name;
                size_t newLine;
                uint32_t order;
                if (isBuffer[file]) {
                    // Lines rewrite-includes added have no place in the real
                    // file; a local run never sees them.
                    if (line > 0 && map.map(static_cast<size_t>(line), &name, &newLine, &order, true)) {
                        executed[std::make_pair(order, name)].insert(static_cast<long long>(newLine));
                    }
                } else {
                    // Not in the buffer; sort after everything that is.
                    executed[std::make_pair(UINT32_MAX, oldFiles[file])].insert(line);
                }
            }
            if (!expect(in, &p, "</array>")) {
                *error = "malformed ExecutedLines array in plist";
                return false;
            }
        }
        if (!expect(in, &p, "</dict>")) {
            *error = "unterminated ExecutedLines in plist";
            return false;
        }
        result += executedKey;
        result += "\n  <dict>\n";
        for (const auto &entry : executed) {
            result += "   <key>" + std::to_string(files.intern(entry.first.second)) + "</key>\n   <array>\n";
            for (long long line : entry.second) {
                result += "    <integer>" + std::to_string(line) + "</integer>\n";
            }
            result += "   </array>\n";
        }
        result += "  </dict>";
        pos = p;
    }
    result.append(in, pos, filesKey - pos);
    result += "<key>files</key>\n <array>\n";
    for (const std::string &name : files.names()) {
        result += "  <string>" + xmlEscape(name) + "</string>\n";
    }
    result += " </array>";
    result.append(in, filesEnd, std::string::npos);
    *out = fixMessages(result, map);
    return true;
}

bool rewriteSarif(const std::string &in, const LineMap &map, const std::string &sourceBasename, const std::string &cwd, std::string *out,
                  std::string *error)
{
    nlohmann::json doc = nlohmann::json::parse(in, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) {
        *error = "invalid sarif json";
        return false;
    }
    nlohmann::json &runs = doc["runs"];
    if (!runs.is_array()) {
        *error = "no runs in sarif";
        return false;
    }

    auto uriPath = [](const std::string &uri) -> std::string {
        if (!uri.compare(0, 7, "file://"))
            return percentDecode(uri.substr(7));
        return percentDecode(uri);
    };

    for (nlohmann::json &run : runs) {
        if (!run.is_object())
            continue;
        nlohmann::json oldArtifacts = run.value("artifacts", nlohmann::json::array());
        if (!oldArtifacts.is_array())
            oldArtifacts = nlohmann::json::array();

        std::vector<std::string> oldUris(oldArtifacts.size());
        std::vector<bool> isBuffer(oldArtifacts.size());
        nlohmann::json bufferTemplate = nlohmann::json::object();
        for (size_t i = 0; i < oldArtifacts.size(); ++i) {
            const nlohmann::json &location = oldArtifacts[i].value("location", nlohmann::json::object());
            oldUris[i] = location.value("uri", std::string());
            isBuffer[i] = basename(uriPath(oldUris[i])) == sourceBasename;
            if (isBuffer[i])
                bufferTemplate = oldArtifacts[i];
        }

        // Artifacts that are not the buffer keep their entries; the files the
        // buffer is mapped to get new ones modelled on the buffer's.
        nlohmann::json newArtifacts = nlohmann::json::array();
        std::unordered_map<std::string, size_t> artifactIndexes;
        auto artifactFor = [&](const std::string &uri, const nlohmann::json &model, const std::string &path) -> size_t {
            const auto it = artifactIndexes.find(uri);
            if (it != artifactIndexes.end())
                return it->second;
            nlohmann::json artifact = model;
            artifact["location"] = { { "uri", uri }, { "index", newArtifacts.size() } };
            if (!path.empty()) {
                struct stat st;
                if (!stat(path.c_str(), &st)) {
                    artifact["length"] = static_cast<long long>(st.st_size);
                } else {
                    artifact.erase("length");
                }
            }
            newArtifacts.push_back(std::move(artifact));
            artifactIndexes[uri] = newArtifacts.size() - 1;
            return newArtifacts.size() - 1;
        };

        auto oldIndexOf = [&](const nlohmann::json &artifactLocation) -> long long {
            if (artifactLocation.contains("index") && artifactLocation["index"].is_number_integer()) {
                const long long index = artifactLocation["index"].get<long long>();
                if (index >= 0 && static_cast<size_t>(index) < oldArtifacts.size())
                    return index;
            }
            const std::string uri = artifactLocation.value("uri", std::string());
            for (size_t i = 0; i < oldUris.size(); ++i) {
                if (oldUris[i] == uri)
                    return static_cast<long long>(i);
            }
            return -1;
        };

        auto mapPhysicalLocation = [&](nlohmann::json &physical) {
            if (!physical.contains("artifactLocation") || !physical["artifactLocation"].is_object())
                return;
            nlohmann::json &artifactLocation = physical["artifactLocation"];
            const long long oldIndex = oldIndexOf(artifactLocation);
            if (oldIndex < 0)
                return;
            nlohmann::json *region = physical.contains("region") && physical["region"].is_object() ? &physical["region"] : nullptr;
            std::string file;
            size_t line;
            if (isBuffer[oldIndex] && region && region->contains("startLine") && (*region)["startLine"].is_number_integer() &&
                (*region)["startLine"].get<long long>() > 0 && map.map((*region)["startLine"].get<size_t>(), &file, &line)) {
                const std::string path = absolutePath(file, cwd);
                const std::string uri = "file://" + percentEncode(path);
                const size_t index = artifactFor(uri, bufferTemplate, path);
                artifactLocation = { { "uri", uri }, { "index", index } };
                (*region)["startLine"] = line;
                // clang writes endLine 0 when the range has no valid end; keep it.
                if (region->contains("endLine") && (*region)["endLine"].is_number_integer() && (*region)["endLine"].get<long long>() > 0) {
                    std::string endFile;
                    size_t endLine;
                    if (map.map((*region)["endLine"].get<size_t>(), &endFile, &endLine) && endFile == file) {
                        (*region)["endLine"] = endLine;
                    } else {
                        // The range ends in another file; keep just its start.
                        (*region)["endLine"] = line;
                        region->erase("endColumn");
                    }
                }
            } else {
                const size_t index = artifactFor(oldUris[oldIndex], oldArtifacts[oldIndex], std::string());
                artifactLocation["index"] = index;
                if (!oldUris[oldIndex].empty())
                    artifactLocation["uri"] = oldUris[oldIndex];
            }
        };

        // physicalLocation objects turn up in results, related locations, code
        // flows and fixes; walk everything except the artifacts themselves.
        std::function<void(nlohmann::json &)> walk = [&](nlohmann::json &node) {
            if (node.is_object()) {
                for (auto it = node.begin(); it != node.end(); ++it) {
                    if (it.key() == "physicalLocation" && it.value().is_object()) {
                        mapPhysicalLocation(it.value());
                    }
                    walk(it.value());
                }
            } else if (node.is_array()) {
                for (nlohmann::json &child : node) {
                    walk(child);
                }
            }
        };
        for (auto it = run.begin(); it != run.end(); ++it) {
            if (it.key() != "artifacts")
                walk(it.value());
        }
        std::function<void(nlohmann::json &)> fixText = [&](nlohmann::json &node) {
            if (node.is_object()) {
                for (auto it = node.begin(); it != node.end(); ++it) {
                    if (it.key() == "text" && it.value().is_string()) {
                        it.value() = fixMessages(it.value().get<std::string>(), map);
                    } else {
                        fixText(it.value());
                    }
                }
            } else if (node.is_array()) {
                for (nlohmann::json &child : node) {
                    fixText(child);
                }
            }
        };
        if (run.contains("results"))
            fixText(run["results"]);
        run["artifacts"] = std::move(newArtifacts);
    }
    *out = doc.dump(2);
    return true;
}

bool rewriteFile(const std::string &path, const std::string &format, const LineMap &map, const std::string &sourceBasename, const std::string &cwd,
                 std::string *error)
{
    const bool plist = format.empty() || format == "plist" || format == "plist-multi-file";
    const bool sarif = format == "sarif";
    if (!plist && !sarif)
        return true;

    FILE *f = fopen(path.c_str(), "r");
    if (!f) {
        if (errno == ENOENT) {
            // No findings can still mean no report, depending on the format.
            return true;
        }
        *error = "failed to open " + path + ": " + strerror(errno);
        return false;
    }
    std::string in;
    char buf[16384];
    size_t r;
    while ((r = fread(buf, 1, sizeof(buf), f)) > 0) {
        in.append(buf, r);
    }
    const bool readError = ferror(f);
    fclose(f);
    if (readError) {
        *error = "failed to read " + path;
        return false;
    }

    std::string out;
    if (plist ? !rewritePlist(in, map, sourceBasename, &out, error) : !rewriteSarif(in, map, sourceBasename, cwd, &out, error)) {
        return false;
    }

    f = fopen(path.c_str(), "w");
    if (!f) {
        *error = "failed to open " + path + " for writing: " + strerror(errno);
        return false;
    }
    const bool ok = fwrite(out.data(), 1, out.size(), f) == out.size();
    if (fclose(f) || !ok) {
        *error = "failed to write " + path;
        return false;
    }
    return true;
}

} // namespace AnalyzerReport
