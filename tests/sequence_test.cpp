#include "mold/sequence.hpp"

#include <cstdlib>
#include <iostream>
#include <limits>
#include <source_location>

namespace {

using mold::end_of_session;
using mold::Observation;
using mold::SequenceTracker;
constexpr mold::Session id{'T', 'I', 'C', 'K', 'R', 'I', 'N', 'G', '0', '1'};

void check(bool ok, std::source_location where = std::source_location::current()) {
    if (!ok) {
        std::cerr << where.file_name() << ':' << where.line() << ": sequence check failed\n";
        std::exit(EXIT_FAILURE);
    }
}

void ordinary_session() {
    SequenceTracker t(id);
    check(t.observe({id, 1, 0}) == Observation::in_order);
    check(t.observe({id, 1, 4}) == Observation::in_order);
    check(t.observe({id, 5, 0}) == Observation::in_order);
    check(t.observe({id, 5, 0}) == Observation::in_order);
    check(t.observe({id, 5, 3}) == Observation::in_order);
    check(t.next() == 8 && !t.ended() && !t.clean());
    check(t.observe({id, 8, end_of_session}) == Observation::in_order);
    check(t.observe({id, 8, end_of_session}) == Observation::in_order);
    check(t.next() == 8 && t.ended() && t.clean());
    check(t.observe({id, 8, 1}) == Observation::invalid);
    check(t.observe({id, 9, end_of_session}) == Observation::invalid);
    check(t.next() == 8 && t.errors() == 2 && !t.clean());
}

void overlapping_ranges() {
    SequenceTracker t(id);
    check(t.observe({id, 7, 2}) == Observation::gap);
    check(t.next() == 9 && t.gaps() == 1 && t.missing() == 6);
    check(t.observe({id, 3, 2}) == Observation::late);
    check(t.observe({id, 12, 2}) == Observation::gap);
    // Missing [1,3), [5,7), [9,12). Sequence 14 is fresh.
    check(t.missing() == 7 && t.gaps() == 2);
    check(t.observe({id, 2, 13}) == Observation::overlap);
    check(t.missing() == 1 && t.late() == 8 && t.duplicates() == 6 && t.next() == 15);
    check(t.observe({id, 1, 1}) == Observation::late);
    check(t.observe({id, 1, 14}) == Observation::duplicate);
    check(t.missing() == 0 && t.late() == 9 && t.duplicates() == 20);
    check(t.observe({id, 15, end_of_session}) == Observation::in_order);
    check(!t.clean());
}

void duplicate_without_gap() {
    SequenceTracker t(id);
    check(t.observe({id, 1, 4}) == Observation::in_order);
    check(t.observe({id, 1, 4}) == Observation::duplicate);
    check(t.observe({id, 5, end_of_session}) == Observation::in_order);
    check(t.duplicates() == 4 && t.gaps() == 0 && t.missing() == 0 && !t.clean());
}

void control_gaps() {
    SequenceTracker t(id);
    check(t.observe({id, 1, 3}) == Observation::in_order);
    check(t.observe({id, 6, 0}) == Observation::gap);
    check(t.observe({id, 6, 0}) == Observation::in_order);
    check(t.missing() == 2 && t.gaps() == 1);
    check(t.observe({id, 9, end_of_session}) == Observation::gap);
    check(t.ended() && t.missing() == 5 && t.gaps() == 2 && !t.clean());
    check(t.observe({id, 4, 5}) == Observation::late);
    check(t.missing() == 0 && t.late() == 5 && t.next() == 9 && !t.clean());
}

void rejected_packets() {
    SequenceTracker t(id);
    check(t.observe({{}, 10, end_of_session}) == Observation::wrong_session);
    check(t.observe({id, 0, 2}) == Observation::invalid);
    check(t.observe({id, 1, end_of_session}) == Observation::invalid);
    check(t.next() == 1 && !t.ended() && t.gaps() == 0 && t.errors() == 3);
    check(t.observe({id, 1, 5}) == Observation::in_order);
    check(t.observe({id, 5, 0}) == Observation::invalid);
    check(t.observe({id, 5, end_of_session}) == Observation::invalid);
    check(!t.ended() && t.next() == 6);
    check(t.observe({id, 6, end_of_session}) == Observation::in_order);
    check(t.errors() == 5 && !t.clean());
}

void wide_sequences() {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    SequenceTracker t(id);
    check(t.observe({id, max - 3, 3}) == Observation::gap);
    check(t.next() == max && t.missing() == max - 4);
    check(t.observe({id, max, 1}) == Observation::invalid);
    check(t.observe({id, max - 5, 4}) == Observation::overlap);
    check(t.duplicates() == 2 && t.late() == 2 && t.missing() == max - 6);
    check(t.observe({id, max, end_of_session}) == Observation::in_order);
    check(t.next() == max && t.ended() && !t.clean());
}

}  // namespace

int main() {
    ordinary_session();
    overlapping_ranges();
    duplicate_without_gap();
    control_gaps();
    rejected_packets();
    wide_sequences();
}
