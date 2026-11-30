/**
 * StoreProviderRegistry - Central registry for active and available store providers
 */

#pragma once

#include "store/modStoreProvider.hpp"
#include <memory>
#include <mutex>
#include <string>
#include <vector>

class StoreProviderRegistry {
public:
    static StoreProviderRegistry& instance();

    /** @brief Register a provider (replaces existing provider with the same ID) */
    void registerProvider(std::shared_ptr<IModStoreProvider> provider);

    /** @brief Remove all providers */
    void clear();

    /** @brief Return the currently selected provider (never null; falls back to stub) */
    std::shared_ptr<IModStoreProvider> activeProvider() const;

    /** @brief Look up a provider by its stable string key (falls back to active provider) */
    std::shared_ptr<IModStoreProvider> providerByKey(const std::string& key) const;

    /** @brief Switch active provider by ID */
    bool setActiveProvider(StoreProviderId id);

    /** @brief Switch to the next registered provider in cycle */
    std::shared_ptr<IModStoreProvider> cycleNextProvider();

    /** @brief Return snapshot of all registered providers */
    std::vector<std::shared_ptr<IModStoreProvider>> providers() const;

    /** @brief Number of registered providers */
    size_t providerCount() const;

    /** @brief Force-refresh TID maps and all registered mod/cheat providers on next query */
    void refreshAllProviders();

private:
    StoreProviderRegistry();

    mutable std::mutex m_mutex;
    std::vector<std::shared_ptr<IModStoreProvider>> m_providers;
    size_t m_activeIndex = 0;
};
