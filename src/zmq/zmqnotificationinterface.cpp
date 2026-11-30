// Copyright (c) 2015-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <zmq/zmqnotificationinterface.h>

#include <common/args.h>
#include <kernel/mempool_entry.h>
#include <kernel/types.h>
#include <netbase.h>
#include <primitives/block.h>
#include <primitives/transaction.h>
#include <util/check.h>
#include <util/log.h>
#include <zmq/zmqabstractnotifier.h>
#include <zmq/zmqpublishnotifier.h>
#include <zmq/zmqserver.h>

#include <array>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using kernel::ChainstateRole;

namespace {

constexpr std::array<std::string_view, 5> ZMQ_PUB_TYPES{
    "pubhashblock",
    "pubhashtx",
    "pubrawblock",
    "pubrawtx",
    "pubsequence",
};

std::string NormalizeZmqAddress(std::string address)
{
    if (address.starts_with(ADDR_PREFIX_UNIX)) {
        address.replace(0, ADDR_PREFIX_UNIX.length(), zmq::ADDR_PREFIX_IPC);
    }
    return address;
}

} // namespace

CZMQNotificationInterface::CZMQNotificationInterface() = default;

CZMQNotificationInterface::~CZMQNotificationInterface()
{
    Shutdown();
}

std::list<const CZMQAbstractNotifier*> CZMQNotificationInterface::GetActiveNotifiers() const
{
    std::list<const CZMQAbstractNotifier*> result;
    for (const auto& n : notifiers) {
        result.push_back(n.get());
    }
    return result;
}

size_t CZMQNotificationInterface::CountConfiguredEndpoints(const ArgsManager& args)
{
    std::set<std::string> addresses;
    for (const std::string_view pub_type : ZMQ_PUB_TYPES) {
        for (std::string& address : args.GetArgs("-zmq" + std::string{pub_type})) {
            addresses.insert(NormalizeZmqAddress(std::move(address)));
        }
    }
    return addresses.size();
}

std::unique_ptr<CZMQNotificationInterface> CZMQNotificationInterface::Create(std::function<bool(std::vector<std::byte>&, const CBlockIndex&)> get_block_by_index, std::optional<size_t> max_connections)
{
    std::map<std::string, CZMQNotifierFactory> factories;
    factories["pubhashblock"] = CZMQAbstractNotifier::Create<CZMQPublishHashBlockNotifier>;
    factories["pubhashtx"] = CZMQAbstractNotifier::Create<CZMQPublishHashTransactionNotifier>;
    factories["pubrawblock"] = [&get_block_by_index]() -> std::unique_ptr<CZMQAbstractNotifier> {
        return std::make_unique<CZMQPublishRawBlockNotifier>(get_block_by_index);
    };
    factories["pubrawtx"] = CZMQAbstractNotifier::Create<CZMQPublishRawTransactionNotifier>;
    factories["pubsequence"] = CZMQAbstractNotifier::Create<CZMQPublishSequenceNotifier>;

    std::list<std::unique_ptr<CZMQAbstractNotifier>> notifiers;
    for (const auto& entry : factories)
    {
        std::string arg("-zmq" + entry.first);
        const auto& factory = entry.second;
        for (std::string& arg_address : gArgs.GetArgs(arg)) {
            std::string address{NormalizeZmqAddress(std::move(arg_address))};

            std::unique_ptr<CZMQAbstractNotifier> notifier = factory();
            notifier->SetType(entry.first);
            notifier->SetAddress(address);
            notifier->SetOutboundMessageHighWaterMark(static_cast<int>(gArgs.GetIntArg(arg + "hwm", CZMQAbstractNotifier::DEFAULT_ZMQ_SNDHWM)));
            notifiers.push_back(std::move(notifier));
        }
    }

    if (!notifiers.empty())
    {
        std::unique_ptr<CZMQNotificationInterface> notificationInterface(new CZMQNotificationInterface());
        notificationInterface->notifiers = std::move(notifiers);

        if (notificationInterface->Initialize(max_connections.value_or(zmq::MAX_ZMQ_CONNECTIONS))) {
            return notificationInterface;
        }
    }

    return nullptr;
}

// Called at startup to conditionally set up ZMQ socket(s)
bool CZMQNotificationInterface::Initialize(size_t max_connections)
{
    LogDebug(BCLog::ZMQ, "Initialize notification interface\n");
    Assert(!m_server);

    m_server = std::make_unique<zmq::ZmqServer>(max_connections);

    for (auto& notifier : notifiers) {
        if (notifier->Initialize(*m_server)) {
            LogDebug(BCLog::ZMQ, "Notifier %s ready (address = %s)\n", notifier->GetType(), notifier->GetAddress());
        } else {
            LogDebug(BCLog::ZMQ, "Notifier %s failed (address = %s)\n", notifier->GetType(), notifier->GetAddress());
            return false;
        }
    }

    m_server->Start();
    return true;
}

// Called during shutdown sequence
void CZMQNotificationInterface::Shutdown()
{
    LogDebug(BCLog::ZMQ, "Shutdown notification interface\n");
    if (m_server)
    {
        for (auto& notifier : notifiers) {
            LogDebug(BCLog::ZMQ, "Shutdown notifier %s at %s\n", notifier->GetType(), notifier->GetAddress());
            notifier->Shutdown();
        }
        m_server->Stop();
        m_server.reset();
    }
}

void CZMQNotificationInterface::UpdatedBlockTip(const CBlockIndex *pindexNew, const CBlockIndex *pindexFork, bool fInitialDownload)
{
    if (fInitialDownload || pindexNew == pindexFork) // In IBD or blocks were disconnected without any new ones
        return;

    for (auto& notifier : notifiers) {
        notifier->NotifyBlock(pindexNew);
    }
}

void CZMQNotificationInterface::TransactionAddedToMempool(const NewMempoolTransactionInfo& ptx, uint64_t mempool_sequence)
{
    const CTransaction& tx = *(ptx.info.m_tx);

    for (auto& notifier : notifiers) {
        notifier->NotifyTransaction(tx);
        notifier->NotifyTransactionAcceptance(tx, mempool_sequence);
    }
}

void CZMQNotificationInterface::TransactionRemovedFromMempool(const CTransactionRef& ptx, MemPoolRemovalReason reason, uint64_t mempool_sequence)
{
    // Called for all non-block inclusion reasons
    const CTransaction& tx = *ptx;

    for (auto& notifier : notifiers) {
        notifier->NotifyTransactionRemoval(tx, mempool_sequence);
    }
}

void CZMQNotificationInterface::BlockConnected(const ChainstateRole& role, const std::shared_ptr<const CBlock>& pblock, const CBlockIndex* pindexConnected)
{
    if (role.historical) {
        return;
    }
    for (const CTransactionRef& ptx : pblock->vtx) {
        const CTransaction& tx = *ptx;
        for (auto& notifier : notifiers) {
            notifier->NotifyTransaction(tx);
        }
    }

    // Next we notify BlockConnect listeners for *all* blocks
    for (auto& notifier : notifiers) {
        notifier->NotifyBlockConnect(pindexConnected);
    }
}

void CZMQNotificationInterface::BlockDisconnected(const std::shared_ptr<const CBlock>& pblock, const CBlockIndex* pindexDisconnected)
{
    for (const CTransactionRef& ptx : pblock->vtx) {
        const CTransaction& tx = *ptx;
        for (auto& notifier : notifiers) {
            notifier->NotifyTransaction(tx);
        }
    }

    // Next we notify BlockDisconnect listeners for *all* blocks
    for (auto& notifier : notifiers) {
        notifier->NotifyBlockDisconnect(pindexDisconnected);
    }
}

std::unique_ptr<CZMQNotificationInterface> g_zmq_notification_interface;
