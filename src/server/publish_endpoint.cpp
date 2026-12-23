// SPDX-License-Identifier: Apache-2.0
#include "server/publish_endpoint.hpp"

#include "base/bytes.hpp"
#include "base/constant_time.hpp"
#include "http/publish_request.hpp"
#include "http/request_parser.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <exception>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <sys/socket.h>

namespace wsrv {

/// One publish request: read the head, check who is asking, read the body, publish once, answer
/// once, close. Owned by the endpoint; it removes itself through retire() (deferred, so it is
/// never destroyed inside its own callback).
class PublishEndpoint::Client final : public IEventHandler {
public:
    Client(PublishEndpoint& owner, Fd fd)
        : owner_{owner}, fd_{std::move(fd)},
          parser_{HttpLimits{.max_request_line = kMaxPublishHeadBytes,
                             .max_total_bytes = kMaxPublishHeadBytes,
                             .max_headers = 16}} {}

    /// Register with the loop and start the deadline. On failure the caller drops the client.
    [[nodiscard]] bool start() {
        const Result<WatchHandle> watch = owner_.loop_.watch(fd_.get(), PollEvents::Read, *this);
        if (!watch) {
            return false;
        }
        watch_ = *watch;
        const Result<TimerHandle> timer =
            owner_.loop_.run_after(owner_.config_.request_timeout, [this] { on_deadline(); });
        if (!timer) {
            owner_.loop_.unwatch(*watch_);
            watch_.reset();
            return false;
        }
        timer_ = *timer;
        return true;
    }

    [[nodiscard]] bool done() const noexcept {
        return done_;
    }

    /// True while the client has not yet sent a complete head: it has proved nothing, so it is the
    /// one that makes room when the port is full. A client past the token check (it is sending its
    /// body) has earned its slot and is not.
    [[nodiscard]] bool awaiting_head() const noexcept {
        return !done_ && phase_ == Phase::Head;
    }

    /// Stop everything and close; idempotent. Safe from the destructor of the endpoint.
    void finish() noexcept {
        if (done_) {
            return;
        }
        done_ = true;
        if (timer_) {
            static_cast<void>(owner_.loop_.cancel(*timer_));
            timer_.reset();
        }
        if (watch_) {
            owner_.loop_.unwatch(*watch_);
            watch_.reset();
        }
        fd_.reset();
    }

    void on_event(PollEvents /*events*/) noexcept override {
        if (done_) {
            return;
        }
        try {
            pump();
        } catch (const std::exception&) {
            // Out of memory, or an action that threw: the request ends without an answer. Nothing
            // here can be retried, and the exception must not cross into the event loop.
            finish_and_retire();
        }
    }

private:
    enum class Phase : std::uint8_t { Head, Body };

    void on_deadline() noexcept {
        timer_.reset();  // it fired
        finish_and_retire();
    }

    enum class Step : std::uint8_t { More, Wait, Over };

    /// Edge-triggered: read until the kernel has nothing more, the request is answered, or the
    /// peer is gone.
    void pump() {
        while (!done_ && read_once() == Step::More) {
        }
    }

    /// One read into the head or the body, and what it means.
    Step read_once() {
        const bool head = phase_ == Phase::Head;
        char* into = head ? head_.data() + used_ : body_.data() + body_used_;
        const std::size_t room = head ? head_.size() - used_ : body_.size() - body_used_;
        if (room == 0) {
            reply(400, "request head too large\n");
            return Step::Over;
        }
        const SysResult got = owner_.sys_.read(fd_.get(), into, room);
        if (got.err == EINTR) {
            return Step::More;
        }
        if (got.err == EAGAIN || got.err == EWOULDBLOCK) {
            return Step::Wait;  // wait for more bytes (or the deadline)
        }
        if (got.err != 0 || got.value == 0) {
            finish_and_retire();  // reset or end of stream before a full request
            return Step::Over;
        }
        const auto count = static_cast<std::size_t>(got.value);
        if (head) {
            on_head_bytes(count);
        } else {
            on_body_bytes(count);
        }
        return Step::More;
    }

    void on_head_bytes(std::size_t count) {
        const ByteView fresh = as_bytes(std::string_view{head_.data() + used_, count});
        used_ += count;
        const HttpResult<ParseProgress> progress = parser_.feed(fresh);
        if (!progress) {
            reply(400, "bad request\n");  // 414, 431, 505 and friends are one answer here
            return;
        }
        if (progress->complete) {
            const std::size_t surplus = count - progress->consumed;
            begin_body(
                ByteView{as_bytes(std::string_view{head_.data() + used_ - surplus, surplus})});
        }
    }

    /// The head is complete. Check in this order, and stop at the first failure: what the request
    /// says, who is asking, how much it wants us to hold, whether we are still serving, and only
    /// then reserve the body.
    void begin_body(ByteView surplus) {
        const HttpResult<PublishRequest> request = interpret_publish(parser_.request());
        if (!request) {
            reply(request.error().status, std::string{request.error().reason} + "\n");
            return;
        }
        if (!constant_time_equal(as_bytes(std::string_view{request->bearer}),
                                 as_bytes(std::string_view{owner_.sources_.token}))) {
            reply(401, "credential required\n");  // the same words as a missing one
            return;
        }
        if (request->content_length > owner_.config_.max_body_bytes) {
            reply(413, "body too large\n");
            return;
        }
        if (!owner_.accepting_()) {
            reply(503, "shutting down\n");
            return;
        }
        if (surplus.size() > request->content_length) {
            reply(400, "bytes after the body\n");  // pipelining is not supported
            return;
        }
        request_ = *request;
        body_.resize(request->content_length);  // bounded by max_body_bytes, after authentication
        if (!surplus.empty()) {
            std::memcpy(body_.data(), surplus.data(), surplus.size());
        }
        body_used_ = surplus.size();
        phase_ = Phase::Body;
        if (body_used_ == body_.size()) {
            publish_now();
        }
    }

    void on_body_bytes(std::size_t count) {
        body_used_ += count;
        if (body_used_ == body_.size()) {
            publish_now();
        }
    }

    void publish_now() {
        const PublishMessage message{
            request_.topic, as_bytes(std::string_view{body_}), request_.binary, request_.except};
        const PublishAnswer answer = publish_answer(owner_.sources_.publish(message));
        reply(answer.status, answer.body);
    }

    /// Count it, send it in one non-blocking call, close. A kernel that does not take it all gets a
    /// closed connection: a truncated answer is never left looking complete.
    void reply(int status, std::string_view body) {
        if (const std::optional<Metric> metric = publish_metric(status)) {
            owner_.metrics_.add(*metric);
        }
        if (status >= 400) {
            log_refusal(status);
        }
        const std::string response = publish_response(status, body);
        static_cast<void>(owner_.sys_.send(
            fd_.get(), response.data(), response.size(), MSG_NOSIGNAL | MSG_DONTWAIT));
        finish_and_retire();
    }

    /// ADR-0037: what was refused and with which status, never who or with what credential. The
    /// text is built on the stack from the three digits of the status.
    void log_refusal(int status) const noexcept {
        if (owner_.logger_ == nullptr || !owner_.logger_->enabled(LogLevel::Warn)) {
            return;
        }
        constexpr std::string_view kPrefix = "publish request refused with status ";
        std::array<char, 48> text{};
        char* const end = std::ranges::copy(kPrefix, text.begin()).out;
        const auto converted = std::to_chars(end, text.data() + text.size(), status);
        try {
            owner_.logger_->log(
                LogLevel::Warn,
                "publish_rejected",
                std::string_view{text.data(),
                                 static_cast<std::size_t>(converted.ptr - text.data())});
            // NOLINTNEXTLINE(bugprone-empty-catch): logging never fails a request
        } catch (const std::exception&) {
        }
    }

    void finish_and_retire() noexcept {
        finish();
        owner_.retire(*this);
    }

    PublishEndpoint& owner_;
    Fd fd_;
    std::optional<WatchHandle> watch_;
    std::optional<TimerHandle> timer_;
    HttpRequestParser parser_;
    std::array<char, kMaxPublishHeadBytes> head_{};
    std::size_t used_ = 0;
    std::string body_;  // sized only after the credential and the length were accepted
    std::size_t body_used_ = 0;
    PublishRequest request_;  // valid once the body phase has begun
    Phase phase_ = Phase::Head;
    bool done_ = false;
};

Result<std::unique_ptr<PublishEndpoint>> PublishEndpoint::create(PublishDeps deps,
                                                                 const PublishConfig& config) {
    if (deps.sources.token.size() < kMinPublishTokenBytes || !deps.sources.publish ||
        !deps.accepting) {
        return fail(ErrorCode::InvalidConfig, "publish: needs a token of at least 32 bytes");
    }
    std::unique_ptr<PublishEndpoint> endpoint;
    try {
        endpoint = std::make_unique<PublishEndpoint>(Key{}, std::move(deps), config);
    } catch (const std::bad_alloc&) {
        return fail(ErrorCode::ResourceExhausted, "publish: out of memory");
    }
    if (const Result<void> opened = endpoint->open(); !opened) {
        return std::unexpected{opened.error()};
    }
    return endpoint;
}

/// Bind, listen and start accepting (bind errors surface here, EC-N20).
Result<void> PublishEndpoint::open() {
    auto listener = TcpListener::open(sys_, ListenerConfig{config_.listen});
    if (!listener) {
        return std::unexpected{listener.error()};
    }
    try {
        listener_ = std::make_unique<TcpListener>(std::move(*listener));
        clients_.reserve(config_.max_connections);
        acceptor_ = std::make_unique<Acceptor>(
            loop_,
            *listener_,
            sys_,
            [this](Fd client, Endpoint /*peer*/) { on_accept(std::move(client)); },
            AcceptorConfig{});
    } catch (const std::bad_alloc&) {
        return fail(ErrorCode::ResourceExhausted, "publish: out of memory");
    }
    return acceptor_->start();
}

PublishEndpoint::PublishEndpoint(Key /*unused*/, PublishDeps deps, const PublishConfig& config)
    : loop_{deps.loop}, sys_{deps.sys}, config_{config}, sources_{deps.sources},
      metrics_{deps.metrics}, accepting_{std::move(deps.accepting)}, logger_{deps.logger} {}

PublishEndpoint::~PublishEndpoint() {
    if (acceptor_) {
        acceptor_->stop();
    }
    for (const std::unique_ptr<Client>& client : clients_) {
        client->finish();  // unwatch, cancel the deadline, close
    }
}

void PublishEndpoint::on_accept(Fd client) {
    sweep();  // after this every entry of clients_ is live
    if (clients_.size() >= config_.max_connections && !make_room()) {
        return;  // every slot holds a publisher past the token check: the descriptor is closed
    }
    try {
        clients_.push_back(std::make_unique<Client>(*this, std::move(client)));
    } catch (const std::bad_alloc&) {
        return;
    }
    if (!clients_.back()->start()) {
        clients_.back()->finish();
        sweep();
    }
}

/// The port is full: drop the OLDEST client that has not finished its head (clients_ is in the
/// order they arrived). No credential can be shown before the head is read, so without this
/// `max_connections` silent connections, which anyone who can reach the port may open, would keep
/// every real publisher out for as long as they reconnected (audit finding F2). A client that is
/// sending its body passed the token check and is never the one dropped.
/// @return false when there is none to drop: every slot is an authenticated publisher.
bool PublishEndpoint::make_room() {
    const auto oldest = std::ranges::find_if(
        clients_, [](const std::unique_ptr<Client>& each) { return each->awaiting_head(); });
    if (oldest == clients_.end()) {
        return false;
    }
    (*oldest)->finish();  // unwatch, cancel the deadline, close
    sweep();
    return true;
}

/// Forget the clients that are done. Called when a client arrives and from the deferred retire.
void PublishEndpoint::sweep() {
    std::erase_if(clients_, [](const std::unique_ptr<Client>& each) { return each->done(); });
}

/// A client finished inside its own callback: destroy it at the end of the loop iteration. If the
/// loop cannot take the task, the finished client stays in the list (it is inert) and is swept by
/// the next accept; the list is bounded by 2 * max_connections.
void PublishEndpoint::retire(Client& /*client*/) {
    static_cast<void>(loop_.defer([this] { sweep(); }).has_value());
}

}  // namespace wsrv
