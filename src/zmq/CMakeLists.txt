# Copyright (c) 2023-present The Bitcoin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/license/mit/.

add_library(bitcoin_zmq STATIC EXCLUDE_FROM_ALL
  zmqabstractnotifier.cpp
  zmqnotificationinterface.cpp
  zmqpublishnotifier.cpp
  zmqrpc.cpp
  zmqserver.cpp
  zmtp.cpp
)
target_link_libraries(bitcoin_zmq
  PRIVATE
    core_interface
    bitcoin_common
    bitcoin_util
    univalue
)
