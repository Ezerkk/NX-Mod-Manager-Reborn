/**
 * api/game - Provider-backed game name lookup facade
 */

#include "api/game.hpp"
#include "store/storeProviderRegistry.hpp"

namespace api::game {

NameResult fetchName(const std::string& tid, std::stop_token token) {
    return StoreProviderRegistry::instance().activeProvider()->fetchGameName(tid, token);
}

} // namespace api::game
