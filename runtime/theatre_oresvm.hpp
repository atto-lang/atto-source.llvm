#pragma once
#include "theatre_dispatch.hpp"
#include "oreslang/runtime/NativeOresVM.h"
#include "oreslang/runtime/SupervisorLifecycleFsm.hpp"
#include <cerrno>
#include <csignal>
#include <condition_variable>
#include <mutex>
#include <spawn.h>
#include <sys/wait.h>

namespace atto::theatre {

// Controller-thread owned. Only the linked, pure transition runs on the
// carrier. Guest arguments and results are values, never database handles.
class NativeDirector final {
public:
    using Transition = I (*)(I, I, I);
private:
    static constexpr auto domain = ORES_NATIVE_VM_TRUSTED_PRIVATE;
    struct InvalidTransition {};
    struct Close {
        void operator()(OresNativeVM *vm) const noexcept {
            if (!ores_native_vm_close(vm)) std::terminate();
        }
    };
    Inbox ledger;
    const Transition transition;
    std::vector<I> ids;
    std::vector<OresNativeActorRef> refs;
    std::mutex mutex;
    std::condition_variable changed;
    size_t active = 0;
    uint64_t request = 0;
    I before = 0, delta = 0, result = 0;
    bool done = false, failed = false;
    // Destroy first. The storage connection and callback state outlive all
    // outstanding physical work, including a late completion after timeout.
    std::unique_ptr<OresNativeVM,Close> vm;

    static void failure(void *ctx, size_t, OresNativeActorTerminalFailure) noexcept {
        auto &self = *static_cast<NativeDirector*>(ctx);
        std::lock_guard<std::mutex> lock(self.mutex);
        self.failed = true;
        self.changed.notify_all();
    }
    static void receive(void *ctx, size_t slot, uint64_t token) noexcept {
        auto &self = *static_cast<NativeDirector*>(ctx);
        std::unique_lock<std::mutex> lock(self.mutex);
        if (self.failed || !slot || self.active != slot || self.request != token || self.done) {
            self.failed = true;
        } else {
            I state = self.before, value = self.delta;
            lock.unlock();
            I next = self.transition(state,1,value);
            lock.lock();
            self.result = next;
            self.done = true;
        }
        self.changed.notify_all();
    }
    Inbox::Decision propose(I id, I state, I value) {
        size_t index = 0;
        while (index < ids.size() && ids[index] != id) ++index;
        require(index < refs.size(), "actor outside startup inventory");
        std::unique_lock<std::mutex> lock(mutex);
        require(!active && !failed && request < UINT64_MAX, "retired director");
        active = index+1;
        before = state;
        delta = value;
        done = false;
        if (ores_native_vm_try_send(vm.get(),domain,refs[index],++request) != ORES_NATIVE_SEND_ACCEPTED) {
            failed = true;
            throw std::runtime_error("OresVM refused durable proposal");
        }
        if (!changed.wait_for(lock,std::chrono::seconds(5),[&]{ return failed || done; }))
            failed = true;
        require(!failed, "OresVM turn incomplete");
        active = 0;
        if (result < 0) throw InvalidTransition{};
        return {result,{}};
    }
public:
    NativeDirector(const std::string &location, I tenant, I ns, TurnImage image,
                   Transition guest, size_t workers=0)
        : ledger(location,tenant,ns,false,image), transition(guest), ids(ledger.actors()) {
        require(transition && !ids.empty(), "no durable guest");
        OresNativeVMConfig config{};
        for (auto &d : config.domains) {
            d.actor_slots = ids.size()+1;
            d.mailbox_capacity = 2;
            d.carrier_workers = workers;
            d.context = this;
            d.on_message = receive;
            d.on_failure = failure;
        }
        vm.reset(ores_native_vm_open(&config));
        require(vm != nullptr, "OresVM startup failed");
        const auto parent = ores_native_vm_spawn_ready(vm.get(),domain,0);
        require(parent.scheduler_domain != 0, "supervisor refused");
        for (I id : ids) {
            require(ledger.transactional(id) && ledger.kind(id) == image.kind,
                    "unexpected actor in directory");
            const auto child = ores_native_vm_spawn_supervised_ready(
                vm.get(),domain,refs.size()+1,parent);
            const auto owner = ores_native_vm_supervisor_of(vm.get(),domain,child);
            require(child.scheduler_domain && owner.scheduler_domain == parent.scheduler_domain &&
                    owner.actor_slot == parent.actor_slot && owner.generation == parent.generation,
                    "supervision edge unavailable");
            refs.push_back(child);
        }
    }
    I epoch() const { return ledger.owner_epoch(); }
    I state(I actor) { return ledger.checkpoint(actor); }
    Binding resolve(const std::string &name) { return ledger.resolve(name); }
    std::vector<Binding> addresses(I actor) { return ledger.addresses(actor); }
    Binding bind(const std::string &name, I actor) { return ledger.bind(name,actor); }
    Binding transfer_address(const Binding &expected, I actor) {
        return ledger.transfer_address(expected,actor);
    }
    void unbind(const Binding &expected) { ledger.unbind(expected); }
    I enqueue_by_id(I actor, I message, I value) {
        return ledger.admit_by_id(actor,message,value);
    }
    I enqueue(const Binding &address, I message, I value) {
        return ledger.admit(address,message,value);
    }
    // A deterministic rejected input remains at the FIFO head. Other actors
    // can advance. Authority loss or storage failure stops the whole controller.
    TurnRound recover() {
        TurnRound total;
        for (size_t round=0; round<8193; ++round) {
            TurnRound step;
            for (I id : ids) {
                try {
                    if (ledger.atomic_turn(id,[&](I state,I value) {
                        return propose(id,state,value);
                    })) ++step.processed;
                } catch (const InvalidTransition &) { step.blocked.push_back(id); }
            }
            for (I id : ids) {
                if (!ledger.pending_for(id)) continue;
                if (ledger.relay_one(id,false)) ++step.relayed;
                else step.blocked.push_back(id);
            }
            total.processed += step.processed;
            total.relayed += step.relayed;
            if (!step.processed && !step.relayed) {
                total.blocked = std::move(step.blocked);
                return total;
            }
        }
        throw std::runtime_error("recovery budget exhausted");
    }
};

// Trusted POSIX host. Only restart the recovery command. A nonzero normal
// exit (e.g. wrong image, ownership loss) never authorizes a new attempt.
inline int supervise_recovery(const char *exe, char *const argv[], char *const env[],
                              unsigned budget) {
    using Fsm = oreslang::runtime::SupervisorLifecycleFsm;
    Fsm::State state{};
    require(budget <= 8, "restart budget");
    for (;;) {
        pid_t pid;
        require(state.admissions_open() && !posix_spawn(&pid,exe,nullptr,nullptr,argv,env),
                "cannot start owner");
        int status = 0;
        pid_t retired;
        do { retired = waitpid(pid,&status,0); } while (retired < 0 && errno == EINTR);
        require(retired == pid, "missing physical exit");
        if (WIFEXITED(status)) return WEXITSTATUS(status);
        require(WIFSIGNALED(status), "unknown owner exit");
        int sig = WTERMSIG(status);
        if (sig == SIGTERM || sig == SIGINT || !budget) return 128+sig;
        --budget;
        for (auto event : {Fsm::Kind::restart_requested,Fsm::Kind::actors_finished,
                           Fsm::Kind::physical_release,Fsm::Kind::restart_committed})
            state = Fsm::reduce(state,{event,state.epoch});
    }
}
} // namespace atto::theatre
