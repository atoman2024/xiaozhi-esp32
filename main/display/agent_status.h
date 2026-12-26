#ifndef AGENT_STATUS_H
#define AGENT_STATUS_H

#include <cstdint>
#include <string>

struct AgentStatus {
    std::string agent = "Agent";
    std::string status = "running";
    std::string task;
    std::string usage;
    std::string cost;
    std::string step;
    std::string elapsed;
    std::string detail;
    int progress = -1;  // 0..100, or -1 if unspecified
    int64_t tokens = -1;
    int64_t tokens_in = -1;
    int64_t tokens_out = -1;
    int64_t tokens_limit = -1;
    int ttl_ms = 60000;
    bool notify = false;
};

#endif  // AGENT_STATUS_H
