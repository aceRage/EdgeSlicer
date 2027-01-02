#pragma once

// The way to a Snapmaker U1 through the signed-in Snapmaker account, for U1Page: the plain Moonraker calls over the
// account's connection (SnapmakerAccount.hpp). Pictures, the camera and the lists of files are not among them: the
// printer serves those on its own network only.

#include "SnapmakerCloudRoute.hpp"
#include "U1Page.hpp"

namespace Slic3r {
namespace GUI {

class U1AccountLink : public U1Page::Link
{
public:
    // `id`, `name`: the printer's in the app's lists. `session`: the account's with it.
    U1AccountLink(std::string id, std::string name, std::shared_ptr<SnapmakerCloudRoute::Session> session)
        : m_id(std::move(id)), m_name(std::move(name)), m_session(std::move(session)), m_serial(m_session->serial())
    {}

    std::string    id() const override { return m_id; }
    std::string    name() const override { return m_name; }
    std::string    serial() const override { return m_serial; }
    std::string    address() const override { return {}; }
    bool           on_network() const override { return false; }
    std::string    key() const override { return m_id + "|account"; }
    U1Page::Answer request(const std::string& method, const nlohmann::json& params, int timeout_s) override;
    std::string    picture(const std::string& path, std::string& error, size_t limit = PICTURE_LIMIT) override;

private:
    const std::string                                   m_id, m_name;
    const std::shared_ptr<SnapmakerCloudRoute::Session> m_session;
    const std::string                                   m_serial;
};

} // namespace GUI
} // namespace Slic3r
