#pragma once

#include "arb/api.hpp"
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

namespace arb::tui {
enum class ChatProvider { Claude };
enum class ChatScreen { Markets, Routes };

#ifdef ARB_LOCAL_ONLY
inline constexpr bool external_chat_available = false;
#else
inline constexpr bool external_chat_available = true;
#endif

struct ChatContext {
    ChatScreen screen = ChatScreen::Markets;
    std::string_view asset;
};

// The terminal loop owns the session. Polling does not wait for the provider.
class ChatSession {
  public:
    static constexpr std::size_t question_limit = 2048;
    explicit ChatSession(ChatProvider provider);
    ~ChatSession();

    bool prepare(std::string_view question, const ChatContext &context);
    const std::string &preview() const {
        return preview_;
    }
    void discard_preview() {
        preview_.clear();
    }
    bool send_reviewed();
    bool cancel();
    void reset_context();
    void poll();
    bool active() const {
        return request_ != nullptr;
    }
    const std::string &response() const {
        return response_;
    }
    const std::string &status() const {
        return status_;
    }

  private:
    struct Request;
    ChatProvider provider_;
    std::unique_ptr<Request> request_;
    std::string preview_;
    std::string response_;
    std::string status_ = "Ready";
};
} // namespace arb::tui
