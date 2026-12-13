#include <algorithm>
#include <chrono>
#include <deque>
#include <random>

#include "wp/transport.h"

namespace wp {
namespace {

class ImpairedTransport final : public ITransport {
public:
    ImpairedTransport(std::unique_ptr<ITransport> inner, Impairment imp, std::function<double()> nowMs)
        : inner_(std::move(inner)), imp_(imp), now_(std::move(nowMs)), rng_(imp.seed) {
        if (!now_) {
            const auto t0 = std::chrono::steady_clock::now();
            now_ = [t0] {
                return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            };
        }
    }

    bool listen(std::uint16_t port) override { return inner_->listen(port); }
    ConnId connect(const std::string& address) override { return inner_->connect(address); }
    void disconnect(ConnId conn) override {
        flush(true);
        inner_->disconnect(conn);
    }

    bool send(ConnId conn, const std::vector<std::uint8_t>& bytes, Channel ch) override {
        if (ch == Channel::Unreliable && imp_.lossPercent > 0 &&
            std::uniform_real_distribution<double>(0, 100)(rng_) < imp_.lossPercent)
            return true;  // lost on the way, as far as the sender can tell
        double due = now_() + imp_.latencyMs;
        if (imp_.jitterMs > 0) due += std::uniform_real_distribution<double>(0, imp_.jitterMs)(rng_);
        // Reliable traffic is ordered: never let one overtake an earlier one.
        if (ch == Channel::Reliable) {
            due = std::max(due, lastReliableDue_);
            lastReliableDue_ = due;
        }
        queue_.push_back({due, conn, bytes, ch});
        std::stable_sort(queue_.begin(), queue_.end(), [](const Pending& a, const Pending& b) { return a.due < b.due; });
        return true;
    }

    bool poll(TransportEvent& out) override {
        flush(false);
        return inner_->poll(out);
    }

private:
    struct Pending {
        double due;
        ConnId conn;
        std::vector<std::uint8_t> bytes;
        Channel ch;
    };

    void flush(bool all) {
        const double now = now_();
        while (!queue_.empty() && (all || queue_.front().due <= now)) {
            auto p = std::move(queue_.front());
            queue_.pop_front();
            inner_->send(p.conn, p.bytes, p.ch);
        }
    }

    std::unique_ptr<ITransport> inner_;
    Impairment imp_;
    std::function<double()> now_;
    std::mt19937 rng_;
    std::deque<Pending> queue_;
    double lastReliableDue_ = 0;
};

}  // namespace

std::unique_ptr<ITransport> makeImpairedTransport(std::unique_ptr<ITransport> inner, Impairment imp,
                                                  std::function<double()> nowMs) {
    return std::make_unique<ImpairedTransport>(std::move(inner), imp, std::move(nowMs));
}

}  // namespace wp
