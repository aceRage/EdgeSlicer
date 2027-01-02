#ifndef slic3r_SystemRoots_hpp_
#define slic3r_SystemRoots_hpp_

#include <string>
#include <vector>

namespace Slic3r {

#ifdef _WIN32
// The root certificates Windows trusts for servers (the ROOT store of this user and of the computer), DER. Those
// Windows distrusts, and those it keeps for another use than servers, are left out.
std::vector<std::string> windows_root_certificates();
#endif

} // namespace Slic3r

#endif
