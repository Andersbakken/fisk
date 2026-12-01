#ifndef AnalyzerReport_h
#define AnalyzerReport_h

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

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// A builder runs clang --analyze on our preprocessed source, a single buffer
// with every header pasted in. The diagnostics clang prints honour the line
// markers in that buffer, but the machine-readable reports (plist, sarif) do
// not: every location in them is a line of the one buffer, in a file named
// after the builder's copy of it. These functions map those locations back to
// the files and lines the line markers name, which is what a local run of the
// analyzer would have reported.
namespace AnalyzerReport {

class LineMap
{
public:
    // Built from the preprocessed source, before it is compressed.
    static LineMap create(const unsigned char *data, size_t size);

    bool empty() const { return mEntries.empty(); }

    // Maps a 1-based line of the preprocessed buffer to the file and 1-based
    // line it came from. Returns false for lines before the first line marker.
    // *order, if given, ranks the file by where the buffer first enters it,
    // which is the order clang assigns its file IDs in.
    //
    // When rewrite-includes re-evaluates a conditional it adds a few lines of
    // its own with no line marker in front, then a marker that puts the line
    // count back. Those lines map to lines of the real file they are not, ones
    // the next marker claims again. strict rejects them; otherwise they map the
    // way clang's own presumed locations do.
    bool map(size_t physicalLine, std::string *file, size_t *line, uint32_t *order = nullptr, bool strict = false) const;

private:
    struct Entry
    {
        // First buffer line this entry applies to; it holds until the next one.
        size_t physicalLine;
        uint32_t file;
        size_t line;
    };

    std::vector<std::string> mFiles;
    std::vector<Entry> mEntries;
};

// Analyzer messages quote buffer line numbers too ("Execution continues on
// line N", "declared on line N", "Control jumps to line N"). Rewrites any
// "on line N", "at line N" or "to line N" in text to the real file's line.
std::string fixMessages(const std::string &text, const LineMap &map);

// sourceBasename is the basename of the translation unit; the builder names its
// copy of the preprocessed buffer after it. cwd resolves relative file names
// for formats that want absolute paths. On failure these return false and set
// *error, leaving *out unspecified.
bool rewritePlist(const std::string &in, const LineMap &map, const std::string &sourceBasename, std::string *out, std::string *error);
bool rewriteSarif(const std::string &in, const LineMap &map, const std::string &sourceBasename, const std::string &cwd, std::string *out,
                  std::string *error);

// Rewrites the report at path in place. format is the --analyzer-output value;
// formats without a report file (text) are left alone.
bool rewriteFile(const std::string &path, const std::string &format, const LineMap &map, const std::string &sourceBasename, const std::string &cwd,
                 std::string *error);

} // namespace AnalyzerReport

#endif
