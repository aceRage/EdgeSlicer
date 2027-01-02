#include "MqttTls.hpp"

#include "MqttWire.hpp"
#include "SystemRoots.hpp"
#include "libslic3r/AgentTestMode.hpp"
#ifndef _WIN32
#include "Http.hpp"
#endif

#include <boost/asio/connect.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/write.hpp>
#include <boost/log/trivial.hpp>

#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509_vfy.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace Slic3r {

namespace asio = boost::asio;
namespace ssl  = boost::asio::ssl;
using tcp      = boost::asio::ip::tcp;
using Clock    = std::chrono::steady_clock;
using Error    = boost::system::error_code;

namespace {

constexpr size_t MOST_ROOTS = 32;        // in a PEM text that was handed to us
constexpr size_t QUEUE      = 64;        // packets waiting to be written
constexpr size_t MOST_UNCONFIRMED = 1024;
constexpr size_t LARGEST_PEM = 256 * 1024;

struct BioFree { void operator()(BIO* b) const { BIO_free(b); } };
struct X509Free { void operator()(X509* x) const { X509_free(x); } };
struct KeyFree { void operator()(EVP_PKEY* k) const { EVP_PKEY_free(k); } };
using BioPtr  = std::unique_ptr<BIO, BioFree>;
using X509Ptr = std::unique_ptr<X509, X509Free>;
using KeyPtr  = std::unique_ptr<EVP_PKEY, KeyFree>;

// A key with a password is not one we can use; without this OpenSSL would ask for it on a console.
int no_password(char*, int, int, void*) { return 0; }

BioPtr reader(const std::string& pem)
{
    return BioPtr(pem.empty() || pem.size() > LARGEST_PEM ? nullptr : BIO_new_mem_buf(pem.data(), int(pem.size())));
}

std::vector<X509Ptr> certificates(const std::string& pem)
{
    std::vector<X509Ptr> out;
    if (BioPtr in = reader(pem))
        while (out.size() < MOST_ROOTS) {
            X509Ptr x(PEM_read_bio_X509(in.get(), nullptr, no_password, nullptr));
            if (!x)
                break;
            out.push_back(std::move(x));
        }
    ERR_clear_error();
    return out;
}

// Our certificate (with what signs it) and its key.
bool use_own(SSL_CTX* ctx, const std::string& cert_pem, const std::string& key_pem)
{
    std::vector<X509Ptr> chain = certificates(cert_pem);
    BioPtr               in    = reader(key_pem);
    KeyPtr               key(in ? PEM_read_bio_PrivateKey(in.get(), nullptr, no_password, nullptr) : nullptr);
    bool                 ok = !chain.empty() && key != nullptr && SSL_CTX_use_certificate(ctx, chain.front().get()) == 1 &&
              SSL_CTX_use_PrivateKey(ctx, key.get()) == 1 && SSL_CTX_check_private_key(ctx) == 1;
    for (size_t i = 1; ok && i < chain.size(); ++i)
        ok = SSL_CTX_add1_chain_cert(ctx, chain[i].get()) == 1;
    ERR_clear_error();
    return ok;
}

// What was wrong with the other side's certificate, and how far up its chain (0 = its own). The handshake's thread.
thread_local int s_wrong = X509_V_OK, s_depth = 0;

// The way to a broker, and how far it came: what the log says of a connection that was not made. Numbers and these words only.
enum Step { STEP_PREPARE, STEP_LOOK_UP, STEP_CONNECT, STEP_HANDSHAKE, STEP_SIGN_IN };

void log_step(int step, const char* what, long long number)
{
    static const char* const names[] = { "preparing", "looking up the broker", "connecting", "TLS handshake", "signing in" };
    BOOST_LOG_TRIVIAL(warning) << "[MqttTls] step " << step << " of 4 (" << names[step] << ") failed: " << what << " " << number;
}

// Only looks: the verdict stays OpenSSL's.
int note_verdict(int good, X509_STORE_CTX* ctx)
{
    if (!good) {
        s_wrong = X509_STORE_CTX_get_error(ctx);
        s_depth = X509_STORE_CTX_get_error_depth(ctx);
    }
    return good;
}

void trust_system(SSL_CTX* ctx)
{
    X509_STORE* store = SSL_CTX_get_cert_store(ctx);
#ifdef _WIN32
    for (const std::string& der : windows_root_certificates()) {
        const unsigned char* p = reinterpret_cast<const unsigned char*>(der.data());
        if (X509Ptr x { d2i_X509(nullptr, &p, long(der.size())) })
            X509_STORE_add_cert(store, x.get());
    }
#else
    (void) store;
    // The bundle every HTTPS request of the app is checked against (Http.cpp).
    const char*       env    = std::getenv("SSL_CERT_FILE");
    const std::string bundle = env != nullptr ? std::string(env) : Http::ssl_cert_file_fallback_path(nullptr);
    if (bundle.empty() || SSL_CTX_load_verify_locations(ctx, bundle.c_str(), nullptr) != 1)
        SSL_CTX_set_default_verify_paths(ctx);
#endif
    ERR_clear_error();
}

void trust_pem(SSL_CTX* ctx, const std::string& pem)
{
    for (const X509Ptr& x : certificates(pem))
        X509_STORE_add_cert(SSL_CTX_get_cert_store(ctx), x.get());
    ERR_clear_error();
}

bool plain_host(const std::string& host)
{
    return !host.empty() && host.size() <= 253 && host.front() != '-' && host.front() != '.' && std::all_of(host.begin(), host.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-';
    });
}

} // namespace

struct MqttTls::Impl : std::enable_shared_from_this<MqttTls::Impl>
{
    enum class Stage { Connecting, Greeting, Open, Ended };
    enum class Message { Queued, Writing, Written, Taken, Dropped };
    struct Item
    {
        std::string bytes;
        uint64_t    ticket { 0 };
        bool        last { false };
    };

    Impl(const Config& c, OnMessage m, std::function<void()> e)
        : host(c.host), port(c.port), keep_alive_ms(c.keep_alive_s * 1000), silence_ms(c.silence_ms), write_ms(c.write_ms), on_message(std::move(m)),
          on_end(std::move(e)), wanted(c.wanted), hello(MqttWire::connect(c.client_id, uint16_t(c.keep_alive_s)))
    {}

    // ---- any thread ----

    Fault prepare(const Config& c)
    {
        Error       ec;
        const auto  address = asio::ip::make_address(host, ec);
        const bool  literal = !ec;
        if (port == 0 || (!literal && !plain_host(host)))
            return Fault::Address;
        SSL_CTX* ctx = tls.native_handle();
        if (SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION) != 1)
            return Fault::Unreadable;
        trust_system(ctx);
        trust_pem(ctx, c.ca_pem);
        if (!c.test_roots_pem.empty() && AgentTestMode::loopback_host(host))
            trust_pem(ctx, c.test_roots_pem);
        if (!use_own(ctx, c.cert_pem, c.key_pem))
            return Fault::Unreadable;
        stream.emplace(io, tls);
        SSL*               s     = stream->native_handle();
        X509_VERIFY_PARAM* param = SSL_get0_param(s);
        SSL_set_verify(s, SSL_VERIFY_PEER, note_verdict);
        X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        // Whose certificate it has to be. An address is no server name (RFC 6066): it goes without that extension.
        const bool named = literal ? X509_VERIFY_PARAM_set1_ip_asc(param, address.to_string().c_str()) == 1 :
                                     X509_VERIFY_PARAM_set1_host(param, host.c_str(), 0) == 1 && SSL_set_tlsext_host_name(s, host.c_str()) == 1;
        ERR_clear_error();
        return named ? Fault::None : Fault::Address;
    }

    void start()
    {
        std::thread([self = shared_from_this()] {
            try {
                self->resolve();
            } catch (...) {
                self->end(Fault::Unreachable);
            }
            // Runs until shut() has let go of everything: what is still pending holds on to this object.
            for (;;) {
                try {
                    self->io.run();
                    return;
                } catch (...) {
                    self->end(Fault::Broken);
                }
            }
        }).detach();
    }

    Fault wait_open(int connect_ms, const std::function<bool()>& stop)
    {
        const auto                   until = Clock::now() + std::chrono::milliseconds(connect_ms);
        std::unique_lock<std::mutex> lock(mutex);
        while (stage != Stage::Open && stage != Stage::Ended) {
            cv.wait_for(lock, std::chrono::milliseconds(50));
            const bool late = Clock::now() >= until;
            if (stage == Stage::Open || stage == Stage::Ended)
                break;
            lock.unlock();
            const bool unwanted = stop && stop();
            if ((late || unwanted) && end(unwanted ? Fault::Stopped : Fault::TimedOut) && !unwanted)
                log_step(step, "no answer after ms", connect_ms);
            lock.lock();
        }
        return stage == Stage::Open ? Fault::None : why;
    }

    // Ends it for everybody at once; the socket follows on its own thread. False: it had ended before.
    bool end(Fault fault)
    {
        std::function<void()> tell;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (stage == Stage::Ended)
                return false;
            if (stage == Stage::Open)
                tell = on_end;
            stage = Stage::Ended;
            why   = fault;
            for (Item& i : queue)
                if (i.ticket != 0)
                    messages[i.ticket] = Message::Dropped;
            queue.clear();
            waiting.clear();
            cv.notify_all();
        }
        asio::post(io, [self = shared_from_this()] { self->shut(); });
        if (tell)
            tell();
        return true;
    }

    bool enqueue(Item item)
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (stage != Stage::Open || leaving || queue.size() >= QUEUE)
                return false;
            if (item.last) {
                for (Item& i : queue)
                    if (i.ticket != 0)
                        messages[i.ticket] = Message::Dropped;
                queue.clear();
                leaving = true;
            }
            if (item.ticket != 0)
                messages[item.ticket] = Message::Queued;
            queue.push_back(std::move(item));
        }
        asio::post(io, [self = shared_from_this()] { self->write_next(); });
        return true;
    }

    uint16_t next_packet() // with the mutex
    {
        do
            ++packet;
        while (packet == 0 || waiting.count(packet) != 0 || confirms.count(packet) != 0);
        return packet;
    }

    // ---- the connection's thread ----

    void resolve()
    {
        if (AgentTestMode::refuse_host(host, "connecting to a printer account's broker")) {
            end(Fault::Address);
            return;
        }
        auto self = shared_from_this();
        step      = STEP_LOOK_UP;
        resolver.async_resolve(host, std::to_string(port), tcp::resolver::numeric_service, [self](const Error& ec, tcp::resolver::results_type found) {
            if (ec || self->ended())
                return self->fail(ec);
            self->step = STEP_CONNECT;
            asio::async_connect(self->stream->lowest_layer(), found, [self](const Error& ec, const tcp::endpoint&) {
                if (ec || self->ended())
                    return self->fail(ec);
                Error ignored;
                self->stream->lowest_layer().set_option(tcp::no_delay(true), ignored);
                self->step = STEP_HANDSHAKE;
                self->stream->async_handshake(ssl::stream_base::client, [self](const Error& ec) {
                    if (ec || self->ended())
                        return self->fail(ec, true);
                    self->greet();
                });
            });
        });
    }

    void greet()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (stage != Stage::Connecting)
                return;
            stage = Stage::Greeting;
        }
        step = STEP_SIGN_IN;
        heard = spoke = Clock::now();
        auto self = shared_from_this();
        writing   = true;
        asio::async_write(*stream, asio::buffer(hello), [self](const Error& ec, size_t) {
            self->writing = false;
            if (ec)
                return self->fail(ec);
            self->write_next();
        });
        read_more();
        tick();
    }

    void read_more()
    {
        auto self = shared_from_this();
        stream->async_read_some(asio::buffer(piece), [self](const Error& ec, size_t n) {
            if (self->ended())
                return;
            if (ec)
                return self->fail(ec);
            self->heard = Clock::now();
            self->in.append(self->piece.data(), n);
            if (!self->take_packets())
                return self->end(Fault::Broken), void();
            if (!self->ended())
                self->read_more();
        });
    }

    bool take_packets()
    {
        size_t at = 0;
        for (;;) {
            MqttWire::Frame frame;
            const auto      cut = MqttWire::cut(in.data() + at, in.size() - at, frame);
            if (cut == MqttWire::Cut::Broken)
                return false;
            if (cut == MqttWire::Cut::More)
                break;
            MqttWire::Packet p;
            if (!MqttWire::read(frame.first, in.data() + at + frame.body, frame.length, p))
                return false;
            at += frame.whole();
            if (!take(p))
                return false;
            if (ended())
                return true;
        }
        in.erase(0, at);
        return true;
    }

    bool take(const MqttWire::Packet& p)
    {
        using Kind = MqttWire::Packet::Kind;
        std::unique_lock<std::mutex> lock(mutex);
        if ((p.kind == Kind::ConnAck) != (stage == Stage::Greeting))
            return stage == Stage::Ended; // the broker's first word, and only that, is its yes or no
        switch (p.kind) {
        case Kind::ConnAck:
            if (p.code != 0) {
                lock.unlock();
                log_step(STEP_SIGN_IN, "the broker's answer", p.code);
                end(Fault::Refused);
                return true;
            }
            stage = Stage::Open;
            cv.notify_all();
            return true;
        case Kind::SubAck:
            if (const auto it = waiting.find(p.id); it != waiting.end()) {
                it->second = p.taken ? Heard::Yes : Heard::No;
                cv.notify_all();
            }
            return true;
        case Kind::PubAck:
            if (const auto it = confirms.find(p.id); it != confirms.end()) {
                if (const auto m = messages.find(it->second); m != messages.end())
                    m->second = Message::Taken;
                confirms.erase(it);
            }
            return true;
        case Kind::Message:
            lock.unlock();
            if (p.id != 0 && !enqueue({ MqttWire::acknowledge(p.id) })) {
                lock.lock();
                return leaving || stage == Stage::Ended; // else our own queue is full: nothing is written any more
            }
            if (on_message)
                on_message(p.topic, p.payload);
            return true;
        default: return true;
        }
    }

    void write_next()
    {
        if (writing)
            return;
        bool last = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (stage != Stage::Open || queue.empty())
                return;
            out_ticket = queue.front().ticket;
            last       = queue.front().last;
            out        = std::move(queue.front().bytes);
            queue.pop_front();
            if (out_ticket != 0)
                messages[out_ticket] = Message::Writing;
        }
        writing = true;
        spoke   = Clock::now();
        auto self = shared_from_this();
        asio::async_write(*stream, asio::buffer(out), [self, last](const Error& ec, size_t) {
            self->writing = false;
            if (ec)
                return self->fail(ec);
            {
                std::lock_guard<std::mutex> lock(self->mutex);
                const auto                  m = self->messages.find(self->out_ticket);
                if (m != self->messages.end() && m->second == Message::Writing)
                    m->second = Message::Written;
            }
            if (last)
                self->end(Fault::Stopped);
            else
                self->write_next();
        });
    }

    void tick()
    {
        timer.expires_after(std::chrono::milliseconds(std::max(10, std::min(1000, silence_ms / 6))));
        timer.async_wait([self = shared_from_this()](const Error& ec) {
            if (ec || self->ended())
                return;
            if (self->wanted && !self->leaving_now() && !self->wanted())
                self->enqueue({ MqttWire::disconnect(), 0, true });
            const auto now  = Clock::now();
            const auto over = [now](Clock::time_point since, int ms) { return now - since > std::chrono::milliseconds(ms); };
            if (over(self->heard, self->silence_ms) || (self->writing && over(self->spoke, self->write_ms)))
                return self->end(Fault::Broken), void();
            // Half the keep-alive time, and often enough that a broker that is there is heard in time.
            if (!self->writing && over(self->pinged, std::min(self->keep_alive_ms / 2, self->silence_ms / 3))) {
                self->pinged = now;
                self->enqueue({ MqttWire::ping() });
            }
            self->tick();
        });
    }

    bool ended() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        return stage == Stage::Ended;
    }

    bool leaving_now() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        return leaving;
    }

    void fail(const Error& ec, bool in_handshake = false)
    {
        Fault fault = Fault::Broken;
        Stage at;
        {
            std::lock_guard<std::mutex> lock(mutex);
            at = stage;
        }
        const bool alert = ec.category() == asio::error::get_ssl_category() && ERR_GET_REASON(static_cast<unsigned long>(ec.value())) >= SSL_AD_REASON_OFFSET;
        if (in_handshake) {
            const long verdict = SSL_get_verify_result(stream->native_handle());
            if (verdict == X509_V_ERR_HOSTNAME_MISMATCH || verdict == X509_V_ERR_IP_ADDRESS_MISMATCH)
                fault = Fault::OtherName;
            else if (verdict != X509_V_OK)
                fault = Fault::Untrusted;
            else
                fault = alert ? Fault::Certificate : Fault::Unreachable;
            if (at != Stage::Ended)
                log_step(STEP_HANDSHAKE, "error", ec.value());
            // Numbers only: enough to tell a missing root (20, 19) from an expired certificate (10) or a refused one of ours.
            BOOST_LOG_TRIVIAL(warning) << "[MqttTls] the handshake failed: certificate error " << s_wrong << " at depth " << s_depth << ", TLS alert "
                                       << (alert ? ERR_GET_REASON(static_cast<unsigned long>(ec.value())) - SSL_AD_REASON_OFFSET : 0);
        } else if (at == Stage::Connecting) {
            fault = Fault::Unreachable;
            log_step(step, "error", ec.value());
        } else if (at == Stage::Greeting) { // with TLS 1.3 the broker's word on our certificate comes only now
            fault = alert ? Fault::Certificate : Fault::Refused;
            log_step(step, alert ? "TLS alert" : "error",
                     alert ? ERR_GET_REASON(static_cast<unsigned long>(ec.value())) - SSL_AD_REASON_OFFSET : ec.value());
        }
        ERR_clear_error();
        end(fault);
    }

    void shut()
    {
        Error ignored;
        resolver.cancel();
        timer.cancel();
        if (stream) {
            auto& socket = stream->lowest_layer();
            // What the system still holds is thrown away with it, except after a goodbye.
            if (why != Fault::Stopped || !leaving)
                socket.set_option(asio::socket_base::linger(true, 0), ignored);
            socket.close(ignored);
        }
        work.reset();
    }

    const std::string           host;
    const uint16_t              port;
    const int                   keep_alive_ms, silence_ms, write_ms;
    const OnMessage             on_message;
    const std::function<void()> on_end;
    const std::function<bool()> wanted;

    // Destroyed last to first: what uses the context goes before it.
    asio::io_context                                             io { 1 };
    asio::executor_work_guard<asio::io_context::executor_type>  work { asio::make_work_guard(io) };
    ssl::context                                                 tls { ssl::context::tls_client };
    std::optional<ssl::stream<tcp::socket>>                      stream;
    tcp::resolver                                                resolver { io };
    asio::steady_timer                                           timer { io };

    // Only the connection's thread.
    std::string            hello, out, in;
    std::array<char, 8192> piece {};
    bool                   writing { false };
    uint64_t               out_ticket { 0 };
    Clock::time_point      heard, spoke, pinged { Clock::now() };

    std::atomic<int>             step { STEP_PREPARE };
    mutable std::mutex           mutex; // what follows
    std::condition_variable      cv;
    Stage                        stage { Stage::Connecting };
    Fault                        why { Fault::None };
    bool                         leaving { false };
    std::deque<Item>             queue;
    std::map<uint64_t, Message>  messages;
    std::map<uint16_t, uint64_t> confirms; // packet -> ticket
    std::map<uint16_t, Heard>    waiting;  // subscriptions
    uint64_t                     tickets { 0 };
    uint16_t                     packet { 0 };
};

MqttTls::MqttTls(std::shared_ptr<Impl> impl) : m_impl(std::move(impl)) {}
MqttTls::~MqttTls() { cut(); }

std::unique_ptr<MqttTls> MqttTls::open(const Config& config, OnMessage on_message, std::function<void()> on_end, const std::function<bool()>& stop,
                                       Fault& fault)
{
    try {
        auto impl = std::make_shared<Impl>(config, std::move(on_message), std::move(on_end));
        fault     = impl->prepare(config);
        if (fault != Fault::None) {
            log_step(STEP_PREPARE, fault == Fault::Address ? "the address, fault" : "the certificate or its key, fault", int(fault));
            return nullptr;
        }
        impl->start();
        fault = impl->wait_open(config.connect_ms, stop);
        return fault == Fault::None ? std::unique_ptr<MqttTls>(new MqttTls(impl)) : nullptr;
    } catch (const std::exception&) { // its words can name the host
        fault = Fault::Unreachable;
        return nullptr;
    }
}

bool MqttTls::alive() const
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    return m_impl->stage == Impl::Stage::Open && !m_impl->leaving;
}

MqttTls::Fault MqttTls::fault() const
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    return m_impl->why;
}

MqttTls::Heard MqttTls::subscribe(const std::string& topic, int timeout_ms)
{
    Impl&    c = *m_impl;
    uint16_t id;
    {
        std::lock_guard<std::mutex> lock(c.mutex);
        if (c.stage != Impl::Stage::Open)
            return Heard::Broken;
        id            = c.next_packet();
        c.waiting[id] = Heard::NoAnswer;
    }
    const bool                   sent = c.enqueue({ MqttWire::subscribe(id, topic) });
    std::unique_lock<std::mutex> lock(c.mutex);
    if (sent)
        c.cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] {
            const auto it = c.waiting.find(id);
            return it == c.waiting.end() || it->second != Heard::NoAnswer;
        });
    const auto it = c.waiting.find(id);
    if (!sent || it == c.waiting.end())
        return Heard::Broken;
    const Heard heard = it->second;
    c.waiting.erase(it);
    return heard;
}

uint64_t MqttTls::publish(const std::string& topic, const std::string& payload)
{
    Impl&    c = *m_impl;
    uint64_t ticket;
    uint16_t id;
    {
        std::lock_guard<std::mutex> lock(c.mutex);
        if (c.stage != Impl::Stage::Open || c.confirms.size() >= MOST_UNCONFIRMED)
            return 0;
        ticket         = ++c.tickets;
        id             = c.next_packet();
        c.confirms[id] = ticket;
    }
    if (c.enqueue({ MqttWire::publish(id, topic, payload), ticket }))
        return ticket;
    std::lock_guard<std::mutex> lock(c.mutex);
    c.confirms.erase(id);
    return 0;
}

MqttTls::Left MqttTls::settle(uint64_t ticket)
{
    Impl& c    = *m_impl;
    Left  left = Left::Nothing;
    {
        std::lock_guard<std::mutex> lock(c.mutex);
        const auto                  it = c.messages.find(ticket);
        if (it == c.messages.end())
            return Left::Nothing;
        switch (it->second) {
        case Impl::Message::Queued:
            c.queue.erase(std::remove_if(c.queue.begin(), c.queue.end(), [ticket](const Impl::Item& i) { return i.ticket == ticket; }), c.queue.end());
            break;
        case Impl::Message::Dropped: break;
        case Impl::Message::Writing:
        case Impl::Message::Written: left = Left::Maybe; break;
        case Impl::Message::Taken: left = Left::Yes; break;
        }
        c.messages.erase(it);
        for (auto p = c.confirms.begin(); p != c.confirms.end();)
            p = p->second == ticket ? c.confirms.erase(p) : std::next(p);
    }
    if (left == Left::Maybe)
        c.end(Fault::Broken);
    return left;
}

void MqttTls::answered(uint64_t ticket)
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->messages.erase(ticket);
}

void MqttTls::close()
{
    if (!m_impl->enqueue({ MqttWire::disconnect(), 0, true }))
        cut();
}

void MqttTls::cut() { m_impl->end(Fault::Stopped); }

} // namespace Slic3r
