// Tests for the switches of a virtual board outside the switch chain
// (OffChainVirtualSwitches, RS485Comm::SendDueOffChainVirtualSwitches).
//
// A host-owned board that is not polled - the one carrying the tilt inhibit
// switch - is never reached by the token, so its state never went out and the
// boards never dropped their flippers on a tilt. It goes out between polls
// now, often enough that a board missing one frame cannot keep the old state.

#include <chrono>

#include "ConfigFixture.h"
#include "VirtualSwitches.h"

using ppuc::OffChainVirtualSwitches;

namespace {

using Boards = std::vector<uint8_t>;
const OffChainVirtualSwitches::Clock::time_point kStart{
    std::chrono::seconds(100)};

std::chrono::milliseconds ms(int n) { return std::chrono::milliseconds(n); }

}  // namespace

TEST_CASE("nothing goes out without a virtual board") {
  OffChainVirtualSwitches table;
  CHECK(table.TakeDue(kStart).empty());
  table.Changed(6);
  CHECK(table.TakeDue(kStart).empty());
}

TEST_CASE("a new session sends the state once") {
  OffChainVirtualSwitches table;
  table.Track({6});
  CHECK(table.TakeDue(kStart) == Boards{6});
  CHECK(table.TakeDue(kStart + ms(1)).empty());
}

TEST_CASE("a change goes out at once and on the next two looks") {
  OffChainVirtualSwitches table;
  table.Track({6});
  table.TakeDue(kStart);
  table.Changed(6);
  CHECK(table.TakeDue(kStart + ms(1)) == Boards{6});
  CHECK(table.TakeDue(kStart + ms(2)) == Boards{6});
  CHECK(table.TakeDue(kStart + ms(3)) == Boards{6});
  CHECK(table.TakeDue(kStart + ms(4)).empty());
}

TEST_CASE("the state is repeated about once a second, whatever it is") {
  OffChainVirtualSwitches table;
  table.Track({6, 7});
  table.TakeDue(kStart);
  CHECK(table.TakeDue(kStart + ms(999)).empty());
  CHECK(table.TakeDue(kStart + ms(1000)) == Boards{6, 7});
  CHECK(table.TakeDue(kStart + ms(1001)).empty());
}

TEST_CASE("a resync sends it at once") {
  OffChainVirtualSwitches table;
  table.Track({6});
  table.TakeDue(kStart);
  table.MarkResendDue();
  CHECK(table.TakeDue(kStart + ms(5)) == Boards{6});
  CHECK(table.TakeDue(kStart + ms(6)).empty());
}

TEST_CASE("a board not tracked is not sent") {
  OffChainVirtualSwitches table;
  table.Track({6});
  table.TakeDue(kStart);
  table.Changed(9);
  CHECK(table.TakeDue(kStart + ms(1)).empty());
}

TEST_CASE("a new session forgets the old boards") {
  OffChainVirtualSwitches table;
  table.Track({6});
  table.TakeDue(kStart);
  table.Changed(6);
  table.Track({8});
  CHECK(table.TakeDue(kStart + ms(1)) == Boards{8});
  CHECK(table.TakeDue(kStart + ms(2)).empty());
}
