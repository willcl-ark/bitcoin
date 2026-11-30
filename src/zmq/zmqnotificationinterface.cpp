// Copyright (c) 2015-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <zmq/zmqnotificationinterface.h>

#include <chain.h>
#include <common/args.h>
#include <crypto/common.h>
#include <kernel/mempool_entry.h>
#include <kernel/types.h>
#include <netbase.h>
#include <primitives/block.h>
#include <primitives/transaction.h>
#include <serialize.h>
#include <streams.h>
#include <uint256.h>
#include <util/check.h>
#include <util/expected.h>
#include <util/log.h>
#include <zmq/zmqserver.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

using kernel::ChainstateRole;

namespace {

static_assert(std::is_same_v<size_t, zmq::ZmqServer::EndpointId>);

struct TopicSpec {
    CZMQNotificationInterface::Topic topic;
    std::string_view type;
    std::string_view message;
};

constexpr std::array<TopicSpec, CZMQNotificationInterface::NUM_TOPICS> TOPIC_SPECS{{
    {CZMQNotificationInterface::Topic::HashBlock, "pubhashblock", "hashblock"},
    {CZMQNotificationInterface::Topic::HashTx,    "pubhashtx",    "hashtx"},
    {CZMQNotificationInterface::Topic::RawBlock,  "pubrawblock",  "rawblock"},
    {CZMQNotificationInterface::Topic::RawTx,     "pubrawtx",     "rawtx"},
    {CZMQNotificationInterface::Topic::Sequence,  "pubsequence",  "sequence"},
}};

constexpr const TopicSpec& SpecFor(CZMQNotificationInterface::Topic topic)
{
    return TOPIC_SPECS[static_cast<size_t>(topic)];
}

std::string NormalizeZmqAddress(std::string address)
{
    if (address.starts_with(ADDR_PREFIX_UNIX)) {
        address.replace(0, ADDR_PREFIX_UNIX.length(), zmq::ADDR_PREFIX_IPC);
    }
    return address;
}

std::array<std::byte, 32> ReverseHash(const uint256& hash)
{
    std::array<std::byte, 32> data;
    for (size_t i{0}; i < data.size(); ++i) {
        data[data.size() - 1 - i] = std::byte{hash.begin()[i]};
    }
    return data;
}

template <typename Fn>
void GuardNotification(Fn&& fn)
{
    try {
        fn();
    } catch (const std::exception& e) {
        LogWarning("ZMQ notification error: %s\n", e.what());
    } catch (...) {
        LogWarning("ZMQ notification error: unknown exception\n");
    }
}

} // namespace

CZMQNotificationInterface::CZMQNotificationInterface(GetBlockByIndexFn get_block_by_index)
    : m_get_block_by_index{std::move(get_block_by_index)}
{
}

CZMQNotificationInterface::~CZMQNotificationInterface()
{
    Shutdown();
}

std::vector<CZMQNotificationInterface::ActiveNotifier> CZMQNotificationInterface::GetActiveNotifiers() const
{
    std::vector<ActiveNotifier> result;
    for (const auto& spec : TOPIC_SPECS) {
        for (const auto& n : Notifiers(spec.topic)) {
            result.push_back(ActiveNotifier{
                .type = std::string{spec.type},
                .address = n.address,
                .hwm = n.hwm,
            });
        }
    }
    return result;
}

size_t CZMQNotificationInterface::CountConfiguredEndpoints(const ArgsManager& args)
{
    std::set<std::string> addresses;
    for (const auto& spec : TOPIC_SPECS) {
        const std::string arg{"-zmq" + std::string{spec.type}};
        for (std::string& address : args.GetArgs(arg)) {
            addresses.insert(NormalizeZmqAddress(std::move(address)));
        }
    }
    return addresses.size();
}

std::unique_ptr<CZMQNotificationInterface> CZMQNotificationInterface::Create(GetBlockByIndexFn get_block_by_index, std::optional<size_t> max_connections)
{
    std::unique_ptr<CZMQNotificationInterface> notification_interface(new CZMQNotificationInterface(std::move(get_block_by_index)));
    bool has_any{false};

    for (const auto& spec : TOPIC_SPECS) {
        const std::string arg{"-zmq" + std::string{spec.type}};
        const int hwm_arg{static_cast<int>(gArgs.GetIntArg(arg + "hwm", DEFAULT_ZMQ_SNDHWM))};
        const int hwm{hwm_arg >= 0 ? hwm_arg : DEFAULT_ZMQ_SNDHWM};
        for (std::string& arg_address : gArgs.GetArgs(arg)) {
            notification_interface->Notifiers(spec.topic).push_back(Notifier{
                .address = NormalizeZmqAddress(std::move(arg_address)),
                .hwm = hwm,
            });
            has_any = true;
        }
    }

    if (has_any && notification_interface->Initialize(max_connections.value_or(zmq::MAX_ZMQ_CONNECTIONS))) {
        return notification_interface;
    }

    return nullptr;
}

bool CZMQNotificationInterface::Initialize(size_t max_connections)
{
    LogDebug(BCLog::ZMQ, "Initialize notification interface\n");
    Assert(!m_server);

    m_server = std::make_unique<zmq::ZmqServer>(max_connections);

    for (const auto& spec : TOPIC_SPECS) {
        for (Notifier& n : Notifiers(spec.topic)) {
            LogDebug(BCLog::ZMQ, "Outbound message high water mark for %s at %s is %d\n", spec.type, n.address, n.hwm);
            auto res{m_server->Bind(n.address)};
            if (!res) {
                LogWarning("Failed to bind ZMQ address %s: %s\n", n.address, res.error());
                LogDebug(BCLog::ZMQ, "Notifier %s failed (address = %s)\n", spec.type, n.address);
                return false;
            }
            n.endpoint = *res;
            LogDebug(BCLog::ZMQ, "Notifier %s ready (address = %s)\n", spec.type, n.address);
        }
    }

    m_server->Start();
    return true;
}

void CZMQNotificationInterface::Shutdown()
{
    LogDebug(BCLog::ZMQ, "Shutdown notification interface\n");
    if (m_server) {
        for (const auto& spec : TOPIC_SPECS) {
            for (const auto& n : Notifiers(spec.topic)) {
                LogDebug(BCLog::ZMQ, "Shutdown notifier %s at %s\n", spec.type, n.address);
            }
        }
        m_server->Stop();
        m_server.reset();
    }
}

void CZMQNotificationInterface::Publish(Topic topic, std::span<const std::byte> data)
{
    Assert(m_server);
    const std::string_view message{SpecFor(topic).message};
    for (Notifier& n : Notifiers(topic)) {
        m_server->Publish(n.endpoint, message, data, n.sequence, static_cast<size_t>(n.hwm));
        ++n.sequence;
    }
}

void CZMQNotificationInterface::PublishTransaction(const CTransaction& transaction)
{
    auto& hash_notifiers{Notifiers(Topic::HashTx)};
    auto& raw_notifiers{Notifiers(Topic::RawTx)};
    if (hash_notifiers.empty() && raw_notifiers.empty()) return;

    const uint256 hash{transaction.GetHash().ToUint256()};

    if (!hash_notifiers.empty()) {
        for (const auto& n : hash_notifiers) {
            LogDebug(BCLog::ZMQ, "Publish hashtx %s to %s\n", hash.GetHex(), n.address);
        }
        Publish(Topic::HashTx, ReverseHash(hash));
    }

    if (!raw_notifiers.empty()) {
        bool any_subscribed{false};
        const std::string_view message{SpecFor(Topic::RawTx).message};
        for (const auto& n : raw_notifiers) {
            LogDebug(BCLog::ZMQ, "Publish rawtx %s to %s\n", hash.GetHex(), n.address);
            any_subscribed |= m_server->HasSubscriber(n.endpoint, message);
        }
        if (!any_subscribed) {
            for (Notifier& n : raw_notifiers) {
                ++n.sequence;
            }
            return;
        }

        DataStream ss;
        ss << TX_WITH_WITNESS(transaction);
        Publish(Topic::RawTx, std::span{ss.data(), ss.size()});
    }
}

void CZMQNotificationInterface::PublishSequence(const uint256& hash, char label, std::optional<uint64_t> sequence)
{
    auto& seq_notifiers{Notifiers(Topic::Sequence)};
    if (seq_notifiers.empty()) return;

    for (const auto& n : seq_notifiers) {
        switch (label) {
        case 'C':
            LogDebug(BCLog::ZMQ, "Publish sequence block connect %s to %s\n", hash.GetHex(), n.address);
            break;
        case 'D':
            LogDebug(BCLog::ZMQ, "Publish sequence block disconnect %s to %s\n", hash.GetHex(), n.address);
            break;
        case 'A':
            LogDebug(BCLog::ZMQ, "Publish hashtx mempool acceptance %s to %s\n", hash.GetHex(), n.address);
            break;
        case 'R':
            LogDebug(BCLog::ZMQ, "Publish hashtx mempool removal %s to %s\n", hash.GetHex(), n.address);
            break;
        }
    }

    const std::array<std::byte, 32> reversed{ReverseHash(hash)};
    std::array<std::byte, sizeof(reversed) + sizeof(label) + sizeof(uint64_t)> data;
    std::copy(reversed.begin(), reversed.end(), data.begin());
    data[sizeof(reversed)] = static_cast<std::byte>(label);
    if (sequence) WriteLE64(data.data() + sizeof(reversed) + sizeof(label), *sequence);

    const size_t msg_size{sequence ? data.size() : sizeof(reversed) + sizeof(label)};
    Publish(Topic::Sequence, std::span{data}.first(msg_size));
}

void CZMQNotificationInterface::UpdatedBlockTip(const CBlockIndex* pindexNew, const CBlockIndex* pindexFork, bool fInitialDownload)
{
    if (fInitialDownload || pindexNew == pindexFork) // In IBD or blocks were disconnected without any new ones
        return;

    GuardNotification([&] {
        auto& hash_notifiers{Notifiers(Topic::HashBlock)};
        auto& raw_notifiers{Notifiers(Topic::RawBlock)};
        if (hash_notifiers.empty() && raw_notifiers.empty()) return;

        const uint256 hash{pindexNew->GetBlockHash()};

        if (!hash_notifiers.empty()) {
            for (const auto& n : hash_notifiers) {
                LogDebug(BCLog::ZMQ, "Publish hashblock %s to %s\n", hash.GetHex(), n.address);
            }
            Publish(Topic::HashBlock, ReverseHash(hash));
        }

        if (!raw_notifiers.empty()) {
            bool any_subscribed{false};
            const std::string_view message{SpecFor(Topic::RawBlock).message};
            for (const auto& n : raw_notifiers) {
                LogDebug(BCLog::ZMQ, "Publish rawblock %s to %s\n", hash.GetHex(), n.address);
                any_subscribed |= m_server->HasSubscriber(n.endpoint, message);
            }
            if (!any_subscribed) {
                for (Notifier& n : raw_notifiers) {
                    ++n.sequence;
                }
                return;
            }

            std::vector<std::byte> block;
            if (!m_get_block_by_index(block, *pindexNew)) {
                LogWarning("Error: Can't read block %s from disk for ZMQ rawblock\n", hash.GetHex());
                for (Notifier& n : raw_notifiers) {
                    ++n.sequence;
                }
                return;
            }

            Publish(Topic::RawBlock, block);
        }
    });
}

void CZMQNotificationInterface::TransactionAddedToMempool(const NewMempoolTransactionInfo& ptx, uint64_t mempool_sequence)
{
    GuardNotification([&] {
        const CTransaction& tx{*(ptx.info.m_tx)};

        PublishTransaction(tx);
        PublishSequence(tx.GetHash().ToUint256(), /* Mempool (A)cceptance */ 'A', mempool_sequence);
    });
}

void CZMQNotificationInterface::TransactionRemovedFromMempool(const CTransactionRef& ptx, MemPoolRemovalReason reason, uint64_t mempool_sequence)
{
    // Called for all non-block inclusion reasons
    GuardNotification([&] {
        PublishSequence(ptx->GetHash().ToUint256(), /* Mempool (R)emoval */ 'R', mempool_sequence);
    });
}

void CZMQNotificationInterface::BlockConnected(const ChainstateRole& role, const std::shared_ptr<const CBlock>& pblock, const CBlockIndex* pindexConnected)
{
    if (role.historical) {
        return;
    }
    GuardNotification([&] {
        if (!Notifiers(Topic::HashTx).empty() || !Notifiers(Topic::RawTx).empty()) {
            for (const CTransactionRef& ptx : pblock->vtx) {
                PublishTransaction(*ptx);
            }
        }

        // Next we notify BlockConnect listeners for *all* blocks
        PublishSequence(pindexConnected->GetBlockHash(), /* Block (C)onnect */ 'C');
    });
}

void CZMQNotificationInterface::BlockDisconnected(const std::shared_ptr<const CBlock>& pblock, const CBlockIndex* pindexDisconnected)
{
    GuardNotification([&] {
        if (!Notifiers(Topic::HashTx).empty() || !Notifiers(Topic::RawTx).empty()) {
            for (const CTransactionRef& ptx : pblock->vtx) {
                PublishTransaction(*ptx);
            }
        }

        // Next we notify BlockDisconnect listeners for *all* blocks
        PublishSequence(pindexDisconnected->GetBlockHash(), /* Block (D)isconnect */ 'D');
    });
}

std::unique_ptr<CZMQNotificationInterface> g_zmq_notification_interface;
