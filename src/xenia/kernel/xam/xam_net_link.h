// Game Vault: the System Link network functions as released in Xenia for Game Vault 1.1.8.643 (xam_net_link.cc),
// used for every game that is not on Xbox Live; xam_net.cc (Xenia Netplay's) runs Xbox Live (network_mode 2).
#ifndef XENIA_KERNEL_XAM_XAM_NET_LINK_H_
#define XENIA_KERNEL_XAM_XAM_NET_LINK_H_

#include <cstdint>

namespace xe {
namespace kernel {
class KernelState;
namespace xam {
namespace linkpath {

// True when this game is not on Xbox Live: the released System Link path runs it.
bool Active();
// The game is over: the next one picks its path again.
void EndRun();
// Closes the System Link sockets left at a title's end (KernelState's reset).
void AbandonSockets(KernelState* kernel_state);

uint64_t Old_NetDll_WSACleanup();
uint64_t Old_NetDll_WSACloseEvent();
uint64_t Old_NetDll_WSACreateEvent();
uint64_t Old_NetDll_WSAEventSelect();
uint64_t Old_NetDll_WSAGetLastError();
uint64_t Old_NetDll_WSAGetOverlappedResult();
uint64_t Old_NetDll_WSARecvFrom();
uint64_t Old_NetDll_WSAResetEvent();
uint64_t Old_NetDll_WSASendTo();
uint64_t Old_NetDll_WSASetEvent();
uint64_t Old_NetDll_WSASetLastError();
uint64_t Old_NetDll_WSAStartup();
uint64_t Old_NetDll_WSAStartupEx();
uint64_t Old_NetDll_WSAWaitForMultipleEvents();
uint64_t Old_NetDll_XHttpCrackUrl();
uint64_t Old_NetDll_XHttpOpen();
uint64_t Old_NetDll_XHttpShutdown();
uint64_t Old_NetDll_XHttpStartup();
uint64_t Old_NetDll_XNetCleanup();
uint64_t Old_NetDll_XNetConnect();
uint64_t Old_NetDll_XNetCreateKey();
uint64_t Old_NetDll_XNetDnsLookup();
uint64_t Old_NetDll_XNetDnsRelease();
uint64_t Old_NetDll_XNetGetBroadcastVersionStatus();
uint64_t Old_NetDll_XNetGetConnectStatus();
uint64_t Old_NetDll_XNetGetDebugXnAddr();
uint64_t Old_NetDll_XNetGetEthernetLinkStatus();
uint64_t Old_NetDll_XNetGetOpt();
uint64_t Old_NetDll_XNetGetSystemLinkPort();
uint64_t Old_NetDll_XNetGetTitleXnAddr();
uint64_t Old_NetDll_XNetInAddrToString();
uint64_t Old_NetDll_XNetInAddrToXnAddr();
uint64_t Old_NetDll_XNetQosListen();
uint64_t Old_NetDll_XNetQosLookup();
uint64_t Old_NetDll_XNetQosRelease();
uint64_t Old_NetDll_XNetQosServiceLookup();
uint64_t Old_NetDll_XNetRandom();
uint64_t Old_NetDll_XNetRegisterKey();
uint64_t Old_NetDll_XNetSetSystemLinkPort();
uint64_t Old_NetDll_XNetStartup();
uint64_t Old_NetDll_XNetStartupEx();
uint64_t Old_NetDll_XNetUnregisterInAddr();
uint64_t Old_NetDll_XNetUnregisterKey();
uint64_t Old_NetDll_XNetXnAddrToInAddr();
uint64_t Old_NetDll_XNetXnAddrToMachineId();
uint64_t Old_NetDll_XnpEthernetInterceptSetCallbacks();
uint64_t Old_NetDll_XnpEthernetInterceptXmit();
uint64_t Old_NetDll___WSAFDIsSet();
uint64_t Old_NetDll_accept();
uint64_t Old_NetDll_bind();
uint64_t Old_NetDll_closesocket();
uint64_t Old_NetDll_connect();
uint64_t Old_NetDll_getpeername();
uint64_t Old_NetDll_getsockname();
uint64_t Old_NetDll_getsockopt();
uint64_t Old_NetDll_inet_addr();
uint64_t Old_NetDll_ioctlsocket();
uint64_t Old_NetDll_listen();
uint64_t Old_NetDll_recv();
uint64_t Old_NetDll_recvfrom();
uint64_t Old_NetDll_select();
uint64_t Old_NetDll_send();
uint64_t Old_NetDll_sendto();
uint64_t Old_NetDll_setsockopt();
uint64_t Old_NetDll_shutdown();
uint64_t Old_NetDll_socket();
uint64_t Old_XNetLogonGetMachineID();
uint64_t Old_XNetLogonGetTitleID();
uint64_t Old_XampXAuthGetTitleBuffer();
uint64_t Old_XampXAuthShutdown();
uint64_t Old_XampXAuthStartup();

}  // namespace linkpath
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_XAM_NET_LINK_H_
