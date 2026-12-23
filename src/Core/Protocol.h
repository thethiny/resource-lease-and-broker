#pragma once
#include "Json.h"
#include "LeaseBook.h"
#include <cstdint>

// Pipe protocol: one JSON request per connection, then one JSON reply; a request with "wait" gets a "queued" reply
// first and the final one when it's served.
//   request  {"cmd":"acquire","name":"myproj/main/build","req":"b1","ram":3221225472,"cpu":4,"gpu":0,
//             "vram":0,"forSeconds":900,"what":"core build","wait":false}
//   reply    {"status":"granted","text":"granted   lease 41, 3 GB / 4 cores until 18:40 ...","data":{...}}
// Sizes are bytes, cpu is cores, gpu is percent.
// cmd: acquire, reclaim, release, renew, attach (AgentLease run), mine, status.
// Owner commands (only when the broker runs with --test; the dialog calls LeaseBook directly):
//   owner-game {"on":true}, owner-release {"lease":N}, owner-grant {"ticket":N}, owner-suspend {"lease":N,"on":true},
//   owner-end {"lease":N}

constexpr const wchar_t*	kDefaultPipeName	= L"\\\\.\\pipe\\AgentResourceBroker";
constexpr const wchar_t*	kPipeEnvironment	= L"AGENT_BROKER_PIPE";	// override, for tests
constexpr uint32_t			kMaxMessageBytes	= 64 * 1024;

Reply	HandleRequest(LeaseBook& book, const Json& request, uint32_t callerPid, bool ownerCommands);
Json	ReplyToJson(const Reply& reply);
