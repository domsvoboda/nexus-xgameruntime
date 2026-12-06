// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <string>
#include <cstdint>

namespace nexus::auth
{
// The backend must validate every field; caller assertions are not authentication.
// This is a distinct versioned operation, never an extension of message 3.
struct TicketRequest
{
    std::string provider, account, package, client;
    uint64_t generation{};
    uint32_t title{};
    bool refresh{};
    uint32_t version = 1;
    uint64_t correlation{};
    uint64_t ticketGeneration{};
    bool userOnly = false;
};
struct Tickets
{
    std::string user, device;
    std::string accountId, environment, sandbox;
    uint64_t xuid{}, generation{}, expires{}; // FILETIME, minimum user/device expiry
    uint32_t bindingVersion = 1; // 2: MSA binding; Xbox claims remain core-owned.
    uint64_t ticketGeneration{};
    bool userOnly = false;
};
struct Binding
{
    std::string account, accountId;
    uint64_t generation{}, expires{};
};
}
