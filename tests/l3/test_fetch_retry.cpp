// FetchRetryQueue: a failed polling download is retried with backoff a
// bounded number of times instead of being lost.
#include "sci/l3/FetchRetryQueue.h"

#include <cassert>
#include <iostream>
#include <string>

using sci::l3::FetchRetryQueue;
using Q = FetchRetryQueue<std::string>;
using namespace std::chrono;

int main() {
    assert(Q::delay_before(2) == seconds(15));
    assert(Q::delay_before(3) == seconds(30));
    assert(Q::delay_before(4) == seconds(60));
    assert(Q::delay_before(5) == seconds(120));

    Q q;
    const auto t0 = Q::Clock::time_point{} + hours(1);

    // First fetch failed: retry 2 is due after 15 s, not before.
    assert(q.schedule("k1", "item1", 1, t0));
    assert(q.size() == 1);
    assert(q.take_due(t0 + seconds(14)).empty());
    auto due = q.take_due(t0 + seconds(15));
    assert(due.size() == 1 && due[0].item == "item1" && due[0].attempt == 2);
    assert(q.size() == 0);
    assert(q.take_due(t0 + hours(1)).empty());  // handed out once

    // Walk one key through every attempt; the last failure gives up.
    auto now = t0;
    int attempt = 1;
    while (q.schedule("k2", "item2", attempt, now)) {
        now += Q::delay_before(attempt + 1);
        due = q.take_due(now);
        assert(due.size() == 1 && due[0].attempt == attempt + 1);
        attempt = due[0].attempt;
    }
    assert(attempt == Q::kMaxAttempts);
    assert(q.size() == 0);

    // Several keys come due independently; re-scheduling a key replaces it.
    assert(q.schedule("a", "A", 1, t0));
    assert(q.schedule("b", "B", 2, t0));   // next is attempt 3: 30 s
    assert(q.schedule("a", "A2", 1, t0 + seconds(10)));
    assert(q.size() == 2);
    due = q.take_due(t0 + seconds(20));
    assert(due.empty());
    due = q.take_due(t0 + seconds(25));
    assert(due.size() == 1 && due[0].item == "A2");
    due = q.take_due(t0 + seconds(30));
    assert(due.size() == 1 && due[0].item == "B" && due[0].attempt == 3);

    std::cout << "✅ FetchRetryQueue tests passed" << std::endl;
    return 0;
}
