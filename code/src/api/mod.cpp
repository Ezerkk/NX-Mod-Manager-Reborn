/**
 * api/mod - Provider-backed mod update check facade
 */

#include "api/mod.hpp"
#include "store/storeProviderRegistry.hpp"

namespace api::mod {

ModUpdateCheckResult checkModUpdates(const std::string& gameTid, const std::string& modsJson, std::stop_token token) {
    return StoreProviderRegistry::instance().activeProvider()->checkModUpdates(gameTid, modsJson, token);
}

} // namespace api::mod
