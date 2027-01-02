#pragma once

#include <boost/log/core.hpp>
#include <boost/log/sinks/sync_frontend.hpp>
#include <boost/log/sinks/text_ostream_backend.hpp>
#include <boost/make_shared.hpp>

#include <sstream>
#include <string>

// Everything logged while it lives.
class Logged
{
    using Sink = boost::log::sinks::synchronous_sink<boost::log::sinks::text_ostream_backend>;

public:
    Logged()
    {
        m_sink = boost::make_shared<Sink>();
        m_sink->locked_backend()->add_stream(boost::shared_ptr<std::ostream>(&m_text, [](std::ostream*) {}));
        m_sink->locked_backend()->auto_flush(true);
        boost::log::core::get()->add_sink(m_sink);
        boost::log::core::get()->reset_filter();
        m_enabled = boost::log::core::get()->get_logging_enabled();
        boost::log::core::get()->set_logging_enabled(true);
    }
    ~Logged()
    {
        boost::log::core::get()->remove_sink(m_sink);
        boost::log::core::get()->set_logging_enabled(m_enabled);
    }
    std::string text()
    {
        const auto backend = m_sink->locked_backend(); // nobody writes meanwhile
        return m_text.str();
    }

private:
    std::ostringstream       m_text;
    boost::shared_ptr<Sink>  m_sink;
    bool                     m_enabled { true };
};
