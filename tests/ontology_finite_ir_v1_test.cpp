#include "FiniteOntologyIr.hpp"
#include <iostream>
#include <stdexcept>
#include <string>

int hex(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  throw std::runtime_error("bad hex");
}
int main() {
  std::string line;
  std::size_t count = 0;
  while (std::getline(std::cin, line)) {
    const auto row = atto::ontology::split(line, '\t');
    if (row.size() != 3 || row[2].size() % 2) return 1;
    std::string input;
    for (std::size_t i = 0; i < row[2].size(); i += 2)
      input.push_back(static_cast<char>(16 * hex(row[2][i]) + hex(row[2][i + 1])));
    const auto status = atto::ontology::check(input);
    const auto expected = status == atto::ontology::Status::complete ? "COMPLETE" :
        status == atto::ontology::Status::invalid ? "INVALID" : "INDETERMINATE";
    if (row[0] != expected) { std::cerr << row[1] << ": " << expected << '\n'; return 1; }
    ++count;
  }
  if (count < 20 || !std::cin.eof()) return 1;
  std::cout << "Native finite ontology IR checks: " << count << '\n';
}
