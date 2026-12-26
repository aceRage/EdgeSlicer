#pragma once

#include <boost/filesystem/path.hpp>

#include <cstdint>
#include <ctime>
#include <mutex>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

// Edge, the MCP port: the copies project_open makes under <datadir>/mcp/in, and their removal. Not in OrcaSlicer
// (#17819), which opens the caller's file where it is.
//
// project_open copies the caller's file into a folder of its own, <datadir>/mcp/in/<time>-<n>/, and opens the copy.
// Nothing removed those copies. This notes each copy the running app made and removes it when another project
// takes its place (project_new, project_open) and when the app exits.
//
// What is removed, and what never is:
//  - Only copies this process made and noted. The folder is not swept: another window of the app can share the data
//    folder, and its copies are its own.
//  - Only a copy that is as it was copied (same size, same time written). One the app saved into holds the user's
//    work and stays.
//  - Only inside the folder: the copy's folder must be a real folder (no link, no junction) directly in
//    <datadir>/mcp/in once links are followed, or nothing is touched. The copy is removed as one file and its
//    folder only if that leaves it empty: nothing is removed recursively.
class InboxCopies
{
public:
    // Notes a file this process has just copied into a folder it made for it under the inbox.
    void add(const boost::filesystem::path& file);

    // Removes the noted copies, the one at `keep` aside (the project now on screen), and forgets all but that one.
    // `data_dir` is the app's data folder. Returns how many files were removed.
    int remove(const boost::filesystem::path& data_dir, const boost::filesystem::path& keep = boost::filesystem::path());

    size_t size() const;

private:
    struct Copy
    {
        boost::filesystem::path file;
        std::uintmax_t          size    = 0;
        std::time_t             written = 0;
    };
    mutable std::mutex m_mutex;
    std::vector<Copy>  m_copies;
};

// Copies `source` into a new folder of its own, <data_dir>/mcp/in/<time>-<n>/, under its own name. Empty with `error` set when
// that fails; nothing is left behind then. Any thread. The copy is not noted: InboxCopies::add() does that.
boost::filesystem::path copy_into_inbox(const boost::filesystem::path& data_dir, const boost::filesystem::path& source, std::string& error);

// The copies of this process.
InboxCopies& inbox_copies();

}}} // namespace Slic3r::GUI::Mcp
