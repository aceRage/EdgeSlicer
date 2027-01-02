#pragma once

// The way to a Snapmaker U1 by its IP address, for U1Page: Moonraker over the printer's own HTTP API, and over its
// websocket for the camera's calls, which its firmware answers only there.

#include "SnapmakerLan.hpp"
#include "U1Page.hpp"

namespace Slic3r {
namespace GUI {

class U1LanLink : public U1Page::Link
{
public:
    explicit U1LanLink(SnapmakerLan::Device device) : m_device(std::move(device)) {}

    std::string    id() const override { return "sm:" + m_device.id; }
    std::string    name() const override { return m_device.name.empty() ? m_device.ip : m_device.name; }
    std::string    serial() const override;
    std::string    address() const override;
    U1Page::Answer request(const std::string& method, const nlohmann::json& params, int timeout_s) override;
    std::string    picture(const std::string& path, std::string& error, size_t limit = PICTURE_LIMIT) override;

private:
    U1Page::Answer over_http(const std::string& method, const nlohmann::json& params, int timeout_s) const;
    U1Page::Answer over_socket(const std::string& method, const nlohmann::json& params, int timeout_s) const;

    const SnapmakerLan::Device m_device;
};

} // namespace GUI
} // namespace Slic3r
