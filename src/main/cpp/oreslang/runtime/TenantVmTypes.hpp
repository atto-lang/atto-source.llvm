#pragma once
// Values of typed messages, as JSON text for hosts and as the frames that actors take and answer.
//
// Names, types and replies come from the tenant. So time and memory are bounded by the length of the input, except for
// the JSON that a reply turns into, which may be up to kMaxJsonBytes long. Reading JSON takes up to about 100 times its
// length in memory, so a host should also limit what it takes from others.
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace oreslang::runtime::vm {

// A text that is no actors.json, a value that is not of its type, or a reply that is no frame. what() says which part.
struct ValueRefused : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// The types of a guest's messages, from the actors.json that lower-guest writes next to the library.
//
// An int is a number, a String, a bool and void are a string, true or false, and null. An array is an array, and a class an
// object with all its fields, in their order. An enum is "Case" or {"Case": {its fields}}, a Result {"Ok": value} or
// {"Err": value}, and an Option "None" or {"Some": value}. The arguments of `init` are an array. An ActorRef has no JSON:
// whoever holds one may send to that actor, and JSON can come from anyone.
class ActorTypes {
public:
    static constexpr std::size_t kMaxJsonBytes = std::size_t{16} << 20; // of a value, in both directions
    static constexpr std::size_t kMaxFileBytes = std::size_t{4} << 20;  // of actors.json

    // `library_sha256` is the library's own digest. A file from another build is refused.
    ActorTypes(const std::string& actors_json, const std::string& library_sha256);
    ~ActorTypes();
    ActorTypes(const ActorTypes&) = delete;
    ActorTypes& operator=(const ActorTypes&) = delete;

    // `type` is the name of the message's class or enum, or the type as in actors.json, or "init". If it is empty, the
    // value has to fit exactly one of the types that the actor receives, of which there may be 64 at most.
    std::vector<std::uint8_t> to_frame(std::uint32_t kind, const std::string& type, const std::string& json) const;
    // A reply of that actor, or of main, whose kind comes after the actors.
    std::string from_frame(std::uint32_t kind, const std::uint8_t* frame, std::size_t length) const;

    // An actor that a message may refer to.
    struct Target {
        std::uint64_t ref; // VmActor::guest_ref()
        std::uint32_t kind;
    };
    // For hosts that decide who may send to whom. In this JSON an ActorRef is {"ActorRef": n}, which is targets[n] and has to
    // be an actor of the right kind. So JSON from others must not come in here.
    std::vector<std::uint8_t> to_frame(std::uint32_t kind, const std::string& type, const std::string& json,
                                       const std::vector<Target>& targets) const;
    // A message that an actor of this kind received, for a host that does its work. The JSON is {"type": T, "value": V}, where
    // T is the name of the message's class or enum, or else its type.
    std::string message_from_frame(std::uint32_t kind, const std::uint8_t* frame, std::size_t length) const;

private:
    struct Data;
    std::unique_ptr<Data> data_;
};
} // namespace oreslang::runtime::vm
