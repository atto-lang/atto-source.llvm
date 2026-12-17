// Standalone host VC producer. Inputs are candidate facts, not trusted compiler facts.
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
static std::string emit(std::int64_t max, bool relation, bool upper) {
    if (max < 0) throw std::invalid_argument("negative bound");
    std::string out = "{\"vc\":{\"version\":1,\"theory\":\"affine-int-ge0\",\"id\":\"CBC.withdraw.@ID@\",\"variables\":[\"b\",\"a\"],\"assumptions\":[[\"0\",\"1\",\"0\"],[\"0\",\"0\",\"1\"],[\"@MAX@\",\"-1\",\"0\"],[\"@MAX@\",\"0\",\"-1\"]@REL@],\"goal\":@GOAL@},\"evidence\":@EVIDENCE@}";
    auto replace = [&out](const std::string& key, const std::string& value) {
        std::size_t pos = 0;
        while ((pos = out.find(key, pos)) != std::string::npos) {
            out.replace(pos,key.size(),value);
            pos += value.size();
        }
    };
    const std::string evidence = upper ? (relation ? "{\"kind\":\"combination\",\"witness\":[\"0\",\"0\"],\"weights\":[\"0\",\"1\",\"1\",\"0\",\"0\"]}" : "{\"kind\":\"combination\",\"witness\":[\"0\",\"0\"],\"weights\":[\"0\",\"1\",\"1\",\"0\"]}")
        : (relation ? "{\"kind\":\"combination\",\"witness\":[\"0\",\"0\"],\"weights\":[\"0\",\"0\",\"0\",\"0\",\"1\"]}" : max == 0 ? "{\"kind\":\"combination\",\"witness\":[\"0\",\"0\"],\"weights\":[\"1\",\"0\",\"0\",\"1\"]}" : "{\"kind\":\"counterexample\",\"point\":[\"0\",\"1\"]}");
    replace("@ID@",upper ? "upper" : "lower");
    replace("@REL@",relation ? ",[\"0\",\"1\",\"-1\"]" : "");
    replace("@GOAL@",upper ? "[\"@MAX@\",\"-1\",\"1\"]" : "[\"0\",\"1\",\"-1\"]");
    replace("@MAX@",std::to_string(max));
    replace("@EVIDENCE@",evidence);
    return out;
}
int main() {
    for (std::int64_t bound : {std::numeric_limits<std::int64_t>::max(),std::int64_t{0},std::int64_t{7}}) {
        for (bool relation : {false,true}) {
            std::cout << emit(bound,relation,false) << '\n' << emit(bound,relation,true) << '\n';
        }
    }
}
