#ifndef MQTT_H
#define MQTT_H

#include <functional>
#include <string>
#include <map>
#include <mqtt/async_client.h>
#include <boost/log/trivial.hpp>
#include <memory>
#include <atomic>
#include <cstddef>
#include <mutex>
#include <utility>
#include <boost/filesystem.hpp>

// Number of retries for connection and subscription attempts
#define CONNECT_RETRY_TIME 3
#define SUBSCRIBE_RETRY_TIME 3

// Action listener class to handle MQTT operation callbacks
class action_listener : public virtual mqtt::iaction_listener
{
private:
    std::string name_;  // Name identifier for the listener

public:
    // Constructor with a name for identification
    action_listener(const std::string& name) : name_(name) {}

    // Called when an MQTT operation fails
    void on_failure(const mqtt::token& tok) override
    {
        BOOST_LOG_TRIVIAL(error) << name_ << " operation failed";
        if (tok.get_message_id() != 0) {
            BOOST_LOG_TRIVIAL(error) << "Token: [" << tok.get_message_id() << "]";
        }
    }

    // Called when an MQTT operation succeeds
    void on_success(const mqtt::token& tok) override
    {
        BOOST_LOG_TRIVIAL(debug) << name_ << " operation successful";
        if (tok.get_message_id() != 0) {
            BOOST_LOG_TRIVIAL(debug) << "Token: [" << tok.get_message_id() << "]";
        }
        auto top = tok.get_topics();
        if (top && !top->empty()) {
            BOOST_LOG_TRIVIAL(debug) << "Token topic: '" << (*top)[0] << "'";
        }
    }
};

// A second path for some of a client's topics (GUI/U1LanRoute: a cloud-bound Snapmaker U1's device
// topics carried over the printer's LAN broker). With a route set, Subscribe / Unsubscribe /
// Publish / IsSubscribed ask it first; NotMine sends the call down this client's own session as
// before. The route delivers what its own session receives through MqttClient::Deliver, so the
// owner's callbacks see it as this client's message.
class MqttRoute
{
public:
    enum class Result { NotMine, Ok, Failed };
    virtual ~MqttRoute() = default;
    virtual Result subscribe(const std::string& topic, int qos, std::string& msg)                          = 0;
    virtual Result unsubscribe(const std::string& topic, std::string& msg)                                 = 0;
    virtual Result publish(const std::string& topic, const std::string& payload, int qos, std::string& msg) = 0;
    // Ok = subscribed, Failed = not subscribed, NotMine = ask the client's own session.
    virtual Result is_subscribed(const std::string& topic) const                                           = 0;
    // Every message this client's own session receives, before its callbacks: false drops it.
    virtual bool   accept_own_message(const std::string& topic, const std::string& payload)                = 0;
    // The owner is disconnecting for good: close whatever the route opened.
    virtual void   owner_closing()                                                                         = 0;
};

// Main MQTT client class implementing both callback and action listener interfaces
class MqttClient : public mqtt::callback,
                  public virtual mqtt::iaction_listener,
                  public std::enable_shared_from_this<MqttClient>
{
private:
    // The constructors are private on purpose: MqttClient::create() below is the
    // only way to build a client, so every instance has its self_ populated.
    // connection_lost() arms auto-reconnect from self_; a client built with a
    // raw `new MqttClient(...)` (or make_shared) would silently never reconnect.
    // normal MQTT connect 
    MqttClient(const std::string& server_address,
               const std::string& client_id,
               const std::string& username = "",
               const std::string& password = "",
               bool               clean_session = false);
               
    // SSL/TLS - and use CA connect
    MqttClient(const std::string& server_address, 
               const std::string& client_id,
               const std::string& ca_content,
               const std::string& cert_content = "",
               const std::string& key_content = "",
               const std::string& username = "",
               const std::string& password = "",
               bool clean_session = false);

public:
    // Factory: the supported way to create a MqttClient. It caches the
    // client's own weak reference (self_) exactly when shared ownership is
    // established, so Paho callbacks can arm the reconnect checker from the
    // cached weak_ptr instead of calling shared_from_this() — which throws
    // bad_weak_ptr once the last owner has started destruction (and always
    // threw for raw `new`-ed clients).
    //
    // The deleter (destroy_client) never runs ~MqttClient on a Paho callback thread or on one of
    // this client's own reconnect workers: ~MqttClient disconnects and waits, then calls
    // MQTTAsync_destroy(), which stops the very threads such a callback runs on. When the last
    // reference is dropped there, the destruction moves to a short-lived thread of its own.
    template<typename... Args>
    static std::shared_ptr<MqttClient> create(Args&&... args) {
        std::shared_ptr<MqttClient> p(new MqttClient(std::forward<Args>(args)...), &MqttClient::destroy_client);
        p->self_ = p;
        register_live(p);
        return p;
    }

    // Destructor
    ~MqttClient();

    // Marks the current thread as one that must not destroy a MqttClient (a Paho callback, a
    // reconnect worker) for the lifetime of the scope. Nested scopes are fine.
    class CallbackThreadScope
    {
    public:
        CallbackThreadScope();
        ~CallbackThreadScope();
        CallbackThreadScope(const CallbackThreadScope&)            = delete;
        CallbackThreadScope& operator=(const CallbackThreadScope&) = delete;
    };
    // True inside a CallbackThreadScope on this thread.
    static bool on_callback_thread();
    // How many clients destroy_client() handed to a thread of their own (diagnostics, tests).
    static size_t deferred_destroy_count();

    // Connect to the MQTT broker
    bool Connect(std::string& msg);

    // Disconnect from the MQTT broker
    bool Disconnect(std::string& msg);

    // Subscribe to a specific topic with given QoS
    bool Subscribe(const std::string& topic, int qos, std::string& msg);

    // Unsubscribe from a specific topic
    bool Unsubscribe(const std::string& topic, std::string& msg);

    // Whether a Subscribe() of `topic` on this client has been acknowledged by the broker.
    bool IsSubscribed(const std::string& topic) const;

    // Publish a message to a specific topic with given QoS
    bool Publish(const std::string& topic, const std::string& payload, int qos, std::string& msg);

    // Set callback for handling incoming messages
    void SetMessageCallback(std::function<void(const std::string& topic, const std::string& payload)> callback);
    void SetMessageCallback(std::function<void(const std::string& topic, const std::string& payload, void* this_)> callback);
    // Resolves ambiguity of SetMessageCallback(nullptr) between the two overloads above
    void SetMessageCallback(std::nullptr_t) {
        std::lock_guard<std::mutex> lock(cb_mtx_);
        message_callback_  = nullptr;
        message_callback1_ = nullptr;
    }

    //  add set connect callback
    void SetConnectionFailureCallback(std::function<void()> callback) {
        std::lock_guard<std::mutex> lock(cb_mtx_);
        connection_failure_callback_ = callback;
    }

    // Called (on Paho's thread) each time the session comes back after it had been up before:
    // Paho's automatic reconnect or reconnect_now(). Keep it short; it must not block.
    void SetReconnectedCallback(std::function<void()> callback) {
        std::lock_guard<std::mutex> lock(cb_mtx_);
        reconnected_callback_ = std::move(callback);
    }

    // Connected right now, without CheckConnected()'s error line when it is not.
    bool IsConnected() const { return connected_.load(std::memory_order_acquire); }

    // Callback interface implementations
    void connection_lost(const std::string& cause) override;
    void message_arrived(mqtt::const_message_ptr msg) override;
    void delivery_complete(mqtt::delivery_token_ptr token) override;
    void connected(const std::string& cause) override;

    // Action listener interface implementations
    void on_failure(const mqtt::token& tok) override;
    void on_success(const mqtt::token& tok) override;

    // Check if client is currently connected
    bool CheckConnected();

    // Re-establish the session on a worker thread, e.g. after the PC woke from
    // sleep. A no-op for a client the owner never connected or has since
    // disconnected, and while an earlier reconnect_now() is still at work.
    // Otherwise the session is always bounced (disconnect + connect): after a
    // sleep Paho can still believe the socket is up when it is dead, and its
    // own reconnect() does nothing while it believes that. Connect attempts
    // repeat at MqttReconnectPolicy::RESUME_RETRY_MS for GIVE_UP_AFTER_MS; only
    // when that window closes does the connection-failure callback fire.
    void reconnect_now(const std::string& reason);

    // reconnect_now() on every client built by create() that is still owned.
    // Returns how many were asked. Called by the main frame on system resume.
    static size_t reconnect_all_live(const std::string& reason);
    static size_t live_client_count();

    std::string get_client_id() {return client_id_;}
    const std::string& get_server_address() const { return server_address_; }

    // ---- routing (see MqttRoute) ----
    void                       SetRoute(std::shared_ptr<MqttRoute> route);
    std::shared_ptr<MqttRoute> GetRoute() const;
    // This client's own session, past any route.
    bool SubscribeDirect(const std::string& topic, int qos, std::string& msg);
    bool UnsubscribeDirect(const std::string& topic, std::string& msg);
    bool PublishDirect(const std::string& topic, const std::string& payload, int qos, std::string& msg);
    bool IsSubscribedDirect(const std::string& topic) const;
    // Put `topic` on the list this client subscribes again after a reconnect, without asking the
    // broker now (a route handing its topics back while this session is down).
    void KeepSubscription(const std::string& topic, int qos) { add_topic_to_resubscribe(topic, qos); }
    // Run the message callbacks as if this client's session had received the message.
    void Deliver(const std::string& topic, const std::string& payload);
private:
    // create()'s deleter: see the comment on create().
    static void destroy_client(MqttClient* client);

    void dispatch(const std::string& topic, const std::string& payload);
    mutable std::mutex         route_mtx_;
    std::shared_ptr<MqttRoute> route_;

    // The registry of live clients: weak_ptrs populated by create(), pruned by
    // ~MqttClient, so a system-resume trigger can reach every open session.
    static void register_live(const std::shared_ptr<MqttClient>& client);
    static void unregister_live(const MqttClient* client);

    // The bounce half of reconnect_now(): Disconnect() minus the "the owner
    // wants this session gone" bookkeeping, so a resume never revives a client
    // its owner had closed on purpose.
    bool do_disconnect(std::string& msg);

    // Fires connection_failure_callback_ (copied under cb_mtx_, invoked outside
    // it) at most once per outage; connected() and Connect() re-arm it.
    void report_connection_failure();

    // Sleeps `ms` in short slices, returning early (false) once the watch says
    // stop, so a checker thread never outlives the destructor's wait.
    struct ReconnectWatch;
    static bool sleep_unless_stopped(const std::shared_ptr<ReconnectWatch>& watch, long long ms);
    // True once teardown has begun (tearing_down_ or the watch's stop flag):
    // re-checked by the loops immediately before Disconnect() and
    // report_connection_failure(), so a give-up that lands during teardown
    // does nothing.
    static bool stopping(const MqttClient& self, const ReconnectWatch& watch);
    std::string server_address_;     // MQTT broker address
    std::string client_id_;          // Unique client identifier
    std::unique_ptr<mqtt::async_client> client_;      // Async MQTT client instance
    // Guards message_callback_ / message_callback1_ / connection_failure_callback_,
    // which are read on the Paho callback threads and written from owner threads
    // (including being nulled at the start of ~MqttClient).
    mutable std::mutex cb_mtx_;
    std::function<void(const std::string& topic, const std::string& payload)> message_callback_;  // Message handler
    std::function<void(const std::string& topic, const std::string& payload, void* this_)> message_callback1_;  // Message handler

    mqtt::connect_options connOpts_; // Connection options
    std::atomic<bool> connected_;    // Connection status flag
    mutable std::mutex topics_mtx_;  // Guards topics_to_resubscribe_
    std::map<std::string, int> topics_to_resubscribe_;  // Topics to resubscribe after reconnection
    action_listener subListener_;    // Subscription listener
    int connect_retry_time_;         // Connection retry counter
    int subscribe_retry_time_;       // Subscription retry counter
    std::function<void()> connection_failure_callback_; 
    std::function<void()> reconnected_callback_;

    // True while a lost-session watcher thread is supervising an outage.
    // Cleared by connected(), by Disconnect() and by reconnect_now() (which
    // takes the outage over); the watcher stands down when it sees it clear.
    std::atomic<bool> is_reconnecting;
    // The detached checker threads' bookkeeping, shared with them by
    // shared_ptr so it outlives the client: pending_reconnect_checks counts
    // the threads still alive (the destructor waits for it to reach zero) and
    // stop tells them to leave without touching the client again.
    struct ReconnectWatch {
        std::atomic<int>  pending_reconnect_checks{0};
        std::atomic<bool> stop{false};
    };
    std::shared_ptr<ReconnectWatch> watch_;
    std::atomic<bool> ever_connected_;
    // The owner's intent: set by Connect(), cleared by Disconnect(). A resume
    // only bounces clients whose owner still wants them up.
    std::atomic<bool> wants_connection_{false};
    // Set by a successful Disconnect(), cleared by Connect(): a second Disconnect() (the owner's
    // after a give-up, or ~MqttClient's after the owner's) is a no-op instead of a second
    // teardown of the same Paho session.
    std::atomic<bool> closed_{false};
    // True while a reconnect_now() worker owns the outage: connection_lost()
    // starts no watcher and a failed connect attempt fires no failure callback.
    std::atomic<bool> manual_reconnect_active_{false};
    // The failure callback has been fired for the current outage.
    std::atomic<bool> failure_reported_{false};
    // Set as the very first step of ~MqttClient. Paho callbacks (esp.
    // connection_lost) check it before touching any other member.
    std::atomic<bool> tearing_down_{false};
    // Cached by create() while the client is owned; connection_lost() reads
    // this instead of calling shared_from_this() (which throws bad_weak_ptr
    // once the last owner has started destruction).
    std::weak_ptr<MqttClient> self_;

    // tmp path
    boost::filesystem::path temp_ca_path_;
    boost::filesystem::path temp_cert_path_;
    boost::filesystem::path temp_key_path_;
    
    // clean tmp files
    void cleanup_temp_files();

    //add new fucntion to resubscribe
    void resubscribe_topics();
    void add_topic_to_resubscribe(const std::string& topic, int qos);
    void remove_topic_from_resubscribe(const std::string& topic);
};

#endif // MQTT_H
