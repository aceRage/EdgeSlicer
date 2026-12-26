#include "McpInbox.hpp"
#include "McpPaths.hpp"

#include <boost/filesystem/operations.hpp>
#include <boost/log/trivial.hpp>

#include <atomic>
#include <ctime>
#include <iterator>
#include <string>

namespace Slic3r { namespace GUI { namespace Mcp {

namespace fs = boost::filesystem;

namespace {

// Removes the copy at `file` if it is still the file of `size` written at `written`, in a real folder directly in
// `inbox` (<datadir>/mcp/in, links followed up to the data folder and none below it). True when the file went.
bool remove_copy(const fs::path& inbox, const fs::path& file, std::uintmax_t size, std::time_t written)
{
    boost::system::error_code ec;
    const fs::path            folder = file.parent_path();
    // The folder as it is, not what it may lead to: a link or a junction put in its place is left alone.
    const fs::file_status in_place = fs::symlink_status(folder, ec);
    if (ec || in_place.type() != fs::directory_file)
        return false;
    const fs::path parent = fs::canonical(folder.parent_path(), ec);
    if (ec || path_compare_key(parent) != path_compare_key(inbox))
        return false;
    const fs::file_status copy = fs::symlink_status(file, ec);
    if (ec || copy.type() != fs::regular_file)
        return false;
    const std::uintmax_t now_size = fs::file_size(file, ec);
    if (ec || now_size != size)
        return false;
    const std::time_t now_written = fs::last_write_time(file, ec);
    if (ec || now_written != written)
        return false;
    if (!fs::remove(file, ec) || ec)
        return false;
    // Not recursive: a folder that holds anything else stays, with what it holds.
    fs::remove(folder, ec);
    return true;
}

} // namespace

void InboxCopies::add(const fs::path& file)
{
    boost::system::error_code ec;
    Copy                      copy;
    copy.file = file;
    copy.size = fs::file_size(file, ec);
    if (ec)
        return;
    copy.written = fs::last_write_time(file, ec);
    if (ec)
        return;
    std::lock_guard<std::mutex> lock(m_mutex);
    m_copies.push_back(std::move(copy));
}

int InboxCopies::remove(const fs::path& data_dir, const fs::path& keep)
{
    std::vector<Copy> copies;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        copies.swap(m_copies);
    }
    boost::system::error_code ec;
    const fs::path            base = fs::canonical(data_dir, ec);
    const fs::path            inbox = base / "mcp" / "in";
    const std::string         kept  = keep.empty() ? std::string() : path_compare_key(keep);
    int                       removed = 0;
    std::vector<Copy>         left;
    for (Copy& copy : copies) {
        if (!kept.empty() && path_compare_key(copy.file) == kept) {
            left.push_back(std::move(copy));
            continue;
        }
        if (!ec && remove_copy(inbox, copy.file, copy.size, copy.written))
            ++removed;
        else
            BOOST_LOG_TRIVIAL(info) << "MCP: a copy under mcp/in was left in place (saved into, or no longer as it was made)";
    }
    if (!left.empty()) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_copies.insert(m_copies.end(), std::make_move_iterator(left.begin()), std::make_move_iterator(left.end()));
    }
    return removed;
}

size_t InboxCopies::size() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_copies.size();
}

fs::path copy_into_inbox(const fs::path& data_dir, const fs::path& source, std::string& error)
{
    static std::atomic<unsigned> counter{0};
    char                         stamp[32] = {0};
    const std::time_t            now       = std::time(nullptr);
    std::tm                      local{};
#ifdef _WIN32
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &local);
    boost::system::error_code ec;
    const fs::path            inbox = data_dir / "mcp" / "in";
    fs::create_directories(inbox, ec);
    for (int attempt = 0; attempt < 100; ++attempt) {
        const fs::path dir = inbox / (std::string(stamp) + "-" + std::to_string(++counter));
        if (!fs::create_directory(dir, ec) || ec)
            continue;
        const fs::path copy = dir / source.filename();
        fs::copy_file(source, copy, ec);
        if (!ec)
            return copy;
        error = ec.message();
        boost::system::error_code ig;
        fs::remove(dir, ig); // the folder just made for it, if it is empty
        return {};
    }
    error = "could not make a folder for the copy under the data folder";
    return {};
}

InboxCopies& inbox_copies()
{
    static InboxCopies copies;
    return copies;
}

}}} // namespace Slic3r::GUI::Mcp
