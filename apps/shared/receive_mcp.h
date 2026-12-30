#ifndef NBTV_RECEIVE_MCP_H
#define NBTV_RECEIVE_MCP_H
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct nbtv_mcp nbtv_mcp;
// A separate, local-only listener per app instance. NULL if already in use or unavailable.
nbtv_mcp* nbtv_mcp_start(const char* instance, int images, int callsigns, int notify);
void nbtv_mcp_stop(nbtv_mcp* service);
void nbtv_mcp_permissions(nbtv_mcp* service, int images, int callsigns, int notify);
// Optional HTTP transport, controlled on the GUI thread like the service itself.
// Start/rotate return 1 on success. Failures disable only HTTP, never stdio.
// Port 0 and NULL token mean off. Copy the token before stop/rotate/restart.
int nbtv_mcp_http_start(nbtv_mcp* service, int port);
void nbtv_mcp_http_stop(nbtv_mcp* service);
int nbtv_mcp_http_port(nbtv_mcp* service);
const char* nbtv_mcp_http_token(nbtv_mcp* service);
int nbtv_mcp_http_rotate(nbtv_mcp* service);
// Hosted Claude clients have their own loopback listener, independent of
// stdio and the local bearer token. Reserve the port BEFORE starting a tunnel.
// publish configures an exact HTTPS origin, it never opens a tunnel itself.
int nbtv_mcp_claude_start(nbtv_mcp* service, int port);
// Days for new consent pages only. Existing grants retain their deadline.
// 7, 30, 90 (default), or 365. Reject any other value without changing it.
int nbtv_mcp_claude_set_days(nbtv_mcp* service, int days);
// Live Claude-only history, in minutes: 10 (default), 30, 60, 360, 720, 1440.
// Invalid choices leave the setting unchanged. stdio and bearer HTTP always
// use ten minutes. No history is loaded from disk or restored after expiry.
int nbtv_mcp_claude_set_cache_minutes(nbtv_mcp* service, int minutes);
int64_t nbtv_mcp_claude_remaining_seconds(nbtv_mcp* service);
int nbtv_mcp_claude_publish(nbtv_mcp* service, const char* https_origin);
const char* nbtv_mcp_claude_url(nbtv_mcp* service);
// GUI thread only. Copy immediately. NULL when used, expired or disabled.
const char* nbtv_mcp_claude_code(nbtv_mcp* service);
int nbtv_mcp_claude_connected(nbtv_mcp* service);
// 0 until a reply, then phase * 1000 + HTTP status. Phases: 1 MCP,
// 2 OAuth metadata, 3 registration, 4 authorization, 5 token exchange.
int nbtv_mcp_claude_last_response(nbtv_mcp* service);
int nbtv_mcp_claude_waiting(nbtv_mcp* service);
int nbtv_mcp_claude_renew(nbtv_mcp* service);
void nbtv_mcp_claude_stop(nbtv_mcp* service);
#ifdef __APPLE__
// Opt-in fixed HTTPS origin only. Suspend stops the listener on success.
// Save the opaque grant in Keychain only, consume it once, and never log it.
// Resume requires the identical https://host (no /mcp), port and a valid grant.
int nbtv_mcp_claude_suspend(nbtv_mcp* service, void* buffer, size_t capacity, size_t* used);
int nbtv_mcp_claude_resume(nbtv_mcp* service, const char* origin, int port, const void* buffer, size_t size);
#endif
// All arguments are copied before returning. id must remain stable for HQ revisions.
void nbtv_mcp_receive(nbtv_mcp* service, const char* id, int mode, double timestamp, double snr,
                      const char* callsign, int groups, int received, int width, int height,
                      const uint8_t* rgb, size_t bytes);
void nbtv_mcp_forget(nbtv_mcp* service, const char* id);
void nbtv_mcp_status(nbtv_mcp* service, int synced, int mode, double snr);
int nbtv_mcp_clients(nbtv_mcp* service);
int nbtv_mcp_subscribers(nbtv_mcp* service);
int nbtv_mcp_stdio(const char* instance);
#ifdef __cplusplus
}
#endif
#endif
