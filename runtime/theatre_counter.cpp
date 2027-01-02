// Trusted host executable for the restricted, linked durable Counter guest.
// Store credentials stay in the libpq environment. Never expose stdin as RPC.
#include "theatre_oresvm.hpp"
#include <iostream>
#include <sstream>
#include <cstdlib>
#include <unistd.h>

using namespace atto::theatre;
extern "C" I atto_durable_transition_v1(I,I,I);
#ifdef ATTO_COUNTER_DATA_SYMBOL
extern "C" const unsigned char atto_durable_descriptor_v1[53];
#elif defined(ATTO_COUNTER_FORGE)
extern "C" const unsigned char *atto_durable_state_v1(size_t *) noexcept;
#else
extern "C" I atto_durable_state_size_v1();
extern "C" const unsigned char *atto_durable_state_v1();
#endif

static TurnImage counter_image() {
#ifdef ATTO_COUNTER_DATA_SYMBOL
    // Link script verifies exported object size before linking.
    const size_t size = 53;
    const auto *bytes = atto_durable_descriptor_v1;
#elif defined(ATTO_COUNTER_FORGE)
    size_t size = 0;
    const auto *bytes = atto_durable_state_v1(&size);

#else
    const auto size = static_cast<size_t>(atto_durable_state_size_v1());
    const auto *bytes = atto_durable_state_v1();
#endif
    require(bytes && (size == 53 || size == 55), "counter descriptor invalid");
    const char *digits = "0123456789abcdef";
    std::string layout;
    for (unsigned i=0; i<size; ++i) {
        layout += digits[bytes[i] >> 4];
        layout += digits[bytes[i] & 15];
    }
    return {1,layout};
}

static void report(NativeDirector &director) {
    auto result = director.recover();
    std::cout << "ready " << director.epoch() << " processed " << result.processed
              << " blocked " << result.blocked.size() << std::endl;
}

static void report_binding(const Binding &binding) {
    std::cout << "binding " << binding.name << ' ' << binding.actor << ' '
              << binding.revision << std::endl;
}

int main(int argc, char **argv) try {
    require(argc >= 4, "expected init|start|supervise TENANT NAMESPACE");
    const std::string mode = argv[1];
    const I tenant = number(argv[2]), ns = number(argv[3]);
    require(tenant > 0 && ns > 0, "invalid scope");
    if (mode == "supervise" && argc == 4) {
        char entry[] = "start";
        char *child[] = {argv[0],entry,argv[2],argv[3],nullptr};
        return supervise_recovery("/proc/self/exe",child,environ,3);
    }
#ifdef ATTO_THEATRE_PG
    const std::string location = ""; // libpq PGHOST/PGDATABASE or PGSERVICE
    require(std::getenv("PGDATABASE") || std::getenv("PGSERVICE"),"missing database");
#else
    const char *path = std::getenv("ATTO_THEATRE_DB");
    require(path && *path, "missing ATTO_THEATRE_DB");
    const std::string location = path;
#endif
    const auto image = counter_image();
    if (mode == "init") {
        require(argc >= 6, "expected actor ID and at least one address");
        std::vector<SeedActor> actors{{number(argv[4]),{}}};
        for (int i=5; i<argc; ++i) {
            if (std::string(argv[i]) == "--actor") {
                require(!actors.back().names.empty() && i+2 < argc, "missing actor or address");
                actors.push_back({number(argv[++i]),{}});
            } else actors.back().names.emplace_back(argv[i]);
        }
        Inbox ledger(location,tenant,ns,true,image,actors);
        return 0;
    }
    require(mode == "start" && argc == 4,"unexpected mode or argument");
    NativeDirector director(location,tenant,ns,image,atto_durable_transition_v1);
    report(director);
    // Bounded host commands. Admission and processing are distinct receipts.
    char line[256];
    while (std::cin.getline(line,sizeof line)) {
        std::istringstream input(line);
        std::string op, name, id, payload, extra;
        input >> op;
        const bool direct = op == "admit_id" || op == "send_id";
        if ((direct || op == "admit" || op == "send") &&
            (input >> name >> id >> payload) && !(input >> extra)) {
            auto value = number(payload);
            require(value > 0 && value <= 1000000000, "invalid delta");
            auto seq = direct ? director.enqueue_by_id(number(name),number(id),value)
                              : director.enqueue(director.resolve(name),number(id),value);
            std::cout << "admitted " << seq << std::endl;
            if (op == "send" || op == "send_id") report(director);
        } else if (op == "resolve" && (input >> name) && !(input >> extra)) {
            report_binding(director.resolve(name));
        } else if (op == "addresses" && (input >> id) && !(input >> extra)) {
            const auto names = director.addresses(number(id));
            for (const auto &address : names) report_binding(address);
            std::cout << "addresses " << names.size() << std::endl;
        } else if (op == "bind" && (input >> name >> id) && !(input >> extra)) {
            report_binding(director.bind(name,number(id)));
        } else if (op == "transfer_address" || op == "unbind") {
            std::string from, revision, to;
            require(bool(input >> name >> from >> revision), "expected binding");
            if (op == "transfer_address") require(bool(input >> to), "missing destination");
            require(!(input >> extra), "unexpected argument");
            const Binding expected{name,number(from),number(revision),tenant,ns};
            if (op == "transfer_address") report_binding(director.transfer_address(expected,number(to)));
            else {
                director.unbind(expected);
                std::cout << "unbound" << std::endl;
            }
        } else if (op == "pid" && !(input >> extra)) {
            std::cout << getpid() << std::endl;
        } else if ((op == "state" || op == "state_id") && (input >> name) && !(input >> extra)) {
            auto state = director.state(op == "state_id" ? number(name) : director.resolve(name).actor);
            std::cout << "state " << state << std::endl;
        } else if (op == "drain" && !(input >> extra)) {
            report(director);
        } else throw std::runtime_error("invalid host command");
    }
    return std::cin.eof() ? 0 : 2;
} catch (const std::exception &e) {
    std::cerr << "Theatre: " << e.what() << '\n';
    return 1;
}
