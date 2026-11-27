// SPDX-License-Identifier: GPL-3.0-or-later
// MatchLib versions name the AXI port classes differently: older ones use
// master and slave, newer ones manager and subordinate. axi_names picks what
// the MatchLib in use has. Use it with axi4<Cfg>::read or axi4<Cfg>::write.
#pragma once
#include <type_traits>

namespace cycle6 {

template <class Ch, class = void>
struct axi_names {
  typedef typename Ch::template manager<> manager;
  typedef typename Ch::template subordinate<> subordinate;
};

template <class Ch>
struct axi_names<Ch, std::void_t<typename Ch::template master<>>> {
  typedef typename Ch::template master<> manager;
  typedef typename Ch::template slave<> subordinate;
};

} // namespace cycle6
