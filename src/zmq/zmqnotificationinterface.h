// Copyright (c) 2015-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_ZMQ_ZMQNOTIFICATIONINTERFACE_H
#define BITCOIN_ZMQ_ZMQNOTIFICATIONINTERFACE_H

#include <primitives/transaction.h>
#include <validationinterface.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

class ArgsManager;
class CBlockIndex;
class uint256;

namespace zmq {
class ZmqServer;
} // namespace zmq

class CZMQNotificationInterface final : public CValidationInterface
{
public:
    static constexpr int DEFAULT_ZMQ_SNDHWM{1000};

    enum class Topic : uint8_t {
        HashBlock,
        HashTx,
        RawBlock,
        RawTx,
        Sequence,
    };
    static constexpr size_t NUM_TOPICS{5};

    struct ActiveNotifier {
        std::string type;
        std::string address;
        int hwm;
    };

    using GetBlockByIndexFn = std::function<bool(std::vector<std::byte>&, const CBlockIndex&)>;

    ~CZMQNotificationInterface();

    std::vector<ActiveNotifier> GetActiveNotifiers() const;

    static size_t CountConfiguredEndpoints(const ArgsManager& args);
    static std::unique_ptr<CZMQNotificationInterface> Create(GetBlockByIndexFn get_block_by_index, std::optional<size_t> max_connections = std::nullopt);

protected:
    bool Initialize(size_t max_connections);
    void Shutdown();

    // CValidationInterface
    void TransactionAddedToMempool(const NewMempoolTransactionInfo& tx, uint64_t mempool_sequence) override;
    void TransactionRemovedFromMempool(const CTransactionRef& tx, MemPoolRemovalReason reason, uint64_t mempool_sequence) override;
    void BlockConnected(const kernel::ChainstateRole& role, const std::shared_ptr<const CBlock>& pblock, const CBlockIndex* pindexConnected) override;
    void BlockDisconnected(const std::shared_ptr<const CBlock>& pblock, const CBlockIndex* pindexDisconnected) override;
    void UpdatedBlockTip(const CBlockIndex *pindexNew, const CBlockIndex *pindexFork, bool fInitialDownload) override;

private:
    struct Notifier {
        std::string address;
        size_t endpoint{0};
        int hwm{DEFAULT_ZMQ_SNDHWM};
        uint32_t sequence{0};
    };

    explicit CZMQNotificationInterface(GetBlockByIndexFn get_block_by_index);

    std::vector<Notifier>& Notifiers(Topic topic) { return m_notifiers[static_cast<size_t>(topic)]; }
    const std::vector<Notifier>& Notifiers(Topic topic) const { return m_notifiers[static_cast<size_t>(topic)]; }

    void Publish(Topic topic, std::span<const std::byte> data);
    void PublishTransaction(const CTransaction& transaction);
    void PublishSequence(const uint256& hash, char label, std::optional<uint64_t> sequence = {});

    std::unique_ptr<zmq::ZmqServer> m_server;
    GetBlockByIndexFn m_get_block_by_index;
    std::array<std::vector<Notifier>, NUM_TOPICS> m_notifiers;
};

extern std::unique_ptr<CZMQNotificationInterface> g_zmq_notification_interface;

#endif // BITCOIN_ZMQ_ZMQNOTIFICATIONINTERFACE_H
