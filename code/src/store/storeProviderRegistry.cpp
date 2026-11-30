/**
 * StoreProviderRegistry implementation
 */

#include "store/storeProviderRegistry.hpp"
#include "store/stubStoreProvider.hpp"
#include "store/tidMap.hpp"
#include "utils/appLog.hpp"

StoreProviderRegistry& StoreProviderRegistry::instance() {
    static StoreProviderRegistry reg;
    return reg;
}

StoreProviderRegistry::StoreProviderRegistry() {
    m_providers.push_back(std::make_shared<StubStoreProvider>());
    m_activeIndex = 0;
}

void StoreProviderRegistry::registerProvider(std::shared_ptr<IModStoreProvider> provider) {
    if (!provider) return;
    std::lock_guard lock(m_mutex);

    // Replace stub-only default when real providers are registered
    if (m_providers.size() == 1 && m_providers[0]->id() == StoreProviderId::Stub && provider->id() != StoreProviderId::Stub) {
        m_providers.clear();
        m_activeIndex = 0;
    }

    for (auto& existing : m_providers) {
        if (existing->id() == provider->id()) {
            existing = std::move(provider);
            return;
        }
    }
    m_providers.push_back(std::move(provider));
}

void StoreProviderRegistry::clear() {
    std::lock_guard lock(m_mutex);
    m_providers.clear();
    m_providers.push_back(std::make_shared<StubStoreProvider>());
    m_activeIndex = 0;
}

std::shared_ptr<IModStoreProvider> StoreProviderRegistry::activeProvider() const {
    std::lock_guard lock(m_mutex);
    if (m_providers.empty()) return std::make_shared<StubStoreProvider>();
    size_t idx = m_activeIndex < m_providers.size() ? m_activeIndex : 0;
    return m_providers[idx];
}

std::shared_ptr<IModStoreProvider> StoreProviderRegistry::providerByKey(const std::string& key) const {
    std::lock_guard lock(m_mutex);
    if (!key.empty()) {
        for (const auto& p : m_providers) {
            if (p->providerKey() == key) return p;
        }
    }
    if (m_providers.empty()) return std::make_shared<StubStoreProvider>();
    size_t idx = m_activeIndex < m_providers.size() ? m_activeIndex : 0;
    return m_providers[idx];
}

bool StoreProviderRegistry::setActiveProvider(StoreProviderId id) {
    std::lock_guard lock(m_mutex);
    for (size_t i = 0; i < m_providers.size(); ++i) {
        if (m_providers[i]->id() == id) {
            m_activeIndex = i;
            return true;
        }
    }
    return false;
}

std::shared_ptr<IModStoreProvider> StoreProviderRegistry::cycleNextProvider() {
    std::lock_guard lock(m_mutex);
    if (m_providers.empty()) return std::make_shared<StubStoreProvider>();
    m_activeIndex = (m_activeIndex + 1) % m_providers.size();
    return m_providers[m_activeIndex];
}

std::vector<std::shared_ptr<IModStoreProvider>> StoreProviderRegistry::providers() const {
    std::lock_guard lock(m_mutex);
    return m_providers;
}

size_t StoreProviderRegistry::providerCount() const {
    std::lock_guard lock(m_mutex);
    return m_providers.size();
}

void StoreProviderRegistry::refreshAllProviders() {
    appLog::info("Store", "Manual/auto refresh requested for all sources and TID maps");
    TidMapCache::instance().invalidateRemote();
    auto list = providers();
    for (const auto& prov : list) {
        if (prov) prov->refreshCatalog();
    }
}
