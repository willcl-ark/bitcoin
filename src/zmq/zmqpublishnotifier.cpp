// Copyright (c) 2015-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <zmq/zmqpublishnotifier.h>

#include <chain.h>
#include <crypto/common.h>
#include <primitives/transaction.h>
#include <streams.h>
#include <uint256.h>
#include <util/check.h>
#include <util/expected.h>
#include <util/log.h>
#include <zmq/zmqserver.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

static constexpr std::string_view MSG_HASHBLOCK{"hashblock"};
static constexpr std::string_view MSG_HASHTX{"hashtx"};
static constexpr std::string_view MSG_RAWBLOCK{"rawblock"};
static constexpr std::string_view MSG_RAWTX{"rawtx"};
static constexpr std::string_view MSG_SEQUENCE{"sequence"};

bool CZMQAbstractPublishNotifier::Initialize(zmq::ZmqServer& server)
{
    Assert(!m_server);
    Assert(!m_endpoint);

    LogDebug(BCLog::ZMQ, "Outbound message high water mark for %s at %s is %d\n", type, address, outbound_message_high_water_mark);

    auto res{server.Bind(address)};
    if (!res) {
        LogWarning("Failed to bind ZMQ address %s: %s\n", address, res.error());
        return false;
    }

    m_server = &server;
    m_endpoint = *res;
    return true;
}

void CZMQAbstractPublishNotifier::Shutdown()
{
    m_endpoint.reset();
    m_server = nullptr;
}

bool CZMQAbstractPublishNotifier::SendZmqMessage(std::string_view command, std::span<const std::byte> data)
{
    Assert(m_server);
    Assert(m_endpoint);

    m_server->Publish(*m_endpoint, command, data, nSequence, static_cast<size_t>(outbound_message_high_water_mark));

    /* increment memory only sequence number after sending */
    ++nSequence;

    return true;
}

bool CZMQPublishHashBlockNotifier::NotifyBlock(const CBlockIndex *pindex)
{
    uint256 hash = pindex->GetBlockHash();
    LogDebug(BCLog::ZMQ, "Publish hashblock %s to %s\n", hash.GetHex(), this->address);
    std::array<std::byte, 32> data;
    for (unsigned int i = 0; i < 32; ++i) {
        data[31 - i] = std::byte{hash.begin()[i]};
    }
    return SendZmqMessage(MSG_HASHBLOCK, data);
}

bool CZMQPublishHashTransactionNotifier::NotifyTransaction(const CTransaction &transaction)
{
    uint256 hash = transaction.GetHash().ToUint256();
    LogDebug(BCLog::ZMQ, "Publish hashtx %s to %s\n", hash.GetHex(), this->address);
    std::array<std::byte, 32> data;
    for (unsigned int i = 0; i < 32; ++i) {
        data[31 - i] = std::byte{hash.begin()[i]};
    }
    return SendZmqMessage(MSG_HASHTX, data);
}

bool CZMQPublishRawBlockNotifier::NotifyBlock(const CBlockIndex *pindex)
{
    LogDebug(BCLog::ZMQ, "Publish rawblock %s to %s\n", pindex->GetBlockHash().GetHex(), this->address);
    Assert(m_server);
    Assert(m_endpoint);
    if (!m_server->HasSubscriber(*m_endpoint, MSG_RAWBLOCK)) {
        ++nSequence;
        return true;
    }

    std::vector<std::byte> block{};
    if (!m_get_block_by_index(block, *pindex)) {
        LogWarning("Error: Can't read block %s from disk for ZMQ rawblock\n", pindex->GetBlockHash().GetHex());
        ++nSequence;
        return true;
    }

    return SendZmqMessage(MSG_RAWBLOCK, block);
}

bool CZMQPublishRawTransactionNotifier::NotifyTransaction(const CTransaction &transaction)
{
    uint256 hash = transaction.GetHash().ToUint256();
    LogDebug(BCLog::ZMQ, "Publish rawtx %s to %s\n", hash.GetHex(), this->address);
    Assert(m_server);
    Assert(m_endpoint);
    if (!m_server->HasSubscriber(*m_endpoint, MSG_RAWTX)) {
        ++nSequence;
        return true;
    }

    DataStream ss;
    ss << TX_WITH_WITNESS(transaction);
    return SendZmqMessage(MSG_RAWTX, std::span{ss.data(), ss.size()});
}

// Helper function to send a 'sequence' topic message with the following structure:
//    <32-byte hash> | <1-byte label> | <8-byte LE sequence> (optional)
static bool SendSequenceMsg(CZMQAbstractPublishNotifier& notifier, uint256 hash, char label, std::optional<uint64_t> sequence = {})
{
    std::array<std::byte, sizeof(hash) + sizeof(label) + sizeof(uint64_t)> data;
    for (unsigned int i = 0; i < sizeof(hash); ++i) {
        data[sizeof(hash) - 1 - i] = std::byte{hash.begin()[i]};
    }
    data[sizeof(hash)] = static_cast<std::byte>(label);
    if (sequence) WriteLE64(data.data() + sizeof(hash) + sizeof(label), *sequence);
    return notifier.SendZmqMessage(MSG_SEQUENCE, std::span{data}.first(sequence ? data.size() : sizeof(hash) + sizeof(label)));
}

bool CZMQPublishSequenceNotifier::NotifyBlockConnect(const CBlockIndex *pindex)
{
    uint256 hash = pindex->GetBlockHash();
    LogDebug(BCLog::ZMQ, "Publish sequence block connect %s to %s\n", hash.GetHex(), this->address);
    return SendSequenceMsg(*this, hash, /* Block (C)onnect */ 'C');
}

bool CZMQPublishSequenceNotifier::NotifyBlockDisconnect(const CBlockIndex *pindex)
{
    uint256 hash = pindex->GetBlockHash();
    LogDebug(BCLog::ZMQ, "Publish sequence block disconnect %s to %s\n", hash.GetHex(), this->address);
    return SendSequenceMsg(*this, hash, /* Block (D)isconnect */ 'D');
}

bool CZMQPublishSequenceNotifier::NotifyTransactionAcceptance(const CTransaction &transaction, uint64_t mempool_sequence)
{
    uint256 hash = transaction.GetHash().ToUint256();
    LogDebug(BCLog::ZMQ, "Publish hashtx mempool acceptance %s to %s\n", hash.GetHex(), this->address);
    return SendSequenceMsg(*this, hash, /* Mempool (A)cceptance */ 'A', mempool_sequence);
}

bool CZMQPublishSequenceNotifier::NotifyTransactionRemoval(const CTransaction &transaction, uint64_t mempool_sequence)
{
    uint256 hash = transaction.GetHash().ToUint256();
    LogDebug(BCLog::ZMQ, "Publish hashtx mempool removal %s to %s\n", hash.GetHex(), this->address);
    return SendSequenceMsg(*this, hash, /* Mempool (R)emoval */ 'R', mempool_sequence);
}
