"""Exercise hosted Claude's OAuth + MCP flow over loopback, with synthetic data.

Usage: python3 claude_connector.py /path/to/nbtv_claude_fixture
No redirects, DNS lookups of public names, tunnels, accounts, or real tokens.
"""
import base64
from concurrent.futures import ThreadPoolExecutor
import hashlib
import http.client
import itertools
import json
import secrets
import socket
import subprocess
import sys
import time
from html.parser import HTMLParser
from urllib.parse import parse_qs, urlencode, urlsplit

HOST = "radio.example.com"
ORIGIN = "https://" + HOST
RESOURCE = ORIGIN + "/mcp"
CALLBACK = "https://claude.ai/api/mcp/auth_callback"
INIT = {"jsonrpc": "2.0", "method": "initialize", "id": 1, "params": {
    "protocolVersion": "2025-11-25", "capabilities": {}, "clientInfo": {"name": "Claude", "version": "test"}}}


class Consent(HTMLParser):
    def __init__(self):
        super().__init__()
        self.inputs = {}

    def handle_starttag(self, tag, attrs):
        values = dict(attrs)
        if tag == "input" and "name" in values:
            self.inputs[values["name"]] = values.get("value", "")


def exercise(executable, name, driver, port, local):
    origin = ORIGIN

    def command(line):
        print(line, file=driver.stdin, flush=True)
        reply = driver.stdout.readline()
        assert reply.endswith("\n"), "fixture stopped"
        return reply.rstrip("\r\n")

    def request(path, *, body=None, form=None, token=None, headers=None, plain=False, expected=(200,)):
        # Even the simulated remote proxy and browser only connect to IPv4 loopback.
        h = {"Host": f"127.0.0.1:{local}"} if plain else {"Host": urlsplit(origin).netloc, "X-Forwarded-Proto": "https"}
        if token:
            h["Authorization"] = "Bearer " + token
        if form is not None:
            body = urlencode(form)
            h["Content-Type"] = "application/x-www-form-urlencoded"
        elif body is not None:
            body = json.dumps(body)
            h["Content-Type"] = "application/json"
        h.update(headers or {})
        conn = http.client.HTTPConnection("127.0.0.1", local if plain else port, timeout=6)
        try:
            conn.request("GET" if body is None else "POST", path, body, h)
            response = conn.getresponse()
            assert response.status in expected, f"{path.partition('?')[0]} returned HTTP {response.status}"
            return response.headers, response.read()
        finally:
            conn.close()

    def document(path, **options):
        return json.loads(request(path, **options)[1])

    def last_response(phase, status):
        actual = int(command("last"))
        assert actual == 1000 * phase + status, f"expected phase {phase} HTTP {status}, got {actual}"

    def remaining(days, previous=None):
        seconds = int(command("remaining"))
        assert days * 86400 - 60 <= seconds <= days * 86400, f"expected {days} days, got {seconds} seconds"
        if previous is not None:
            assert seconds <= previous, "active grant was extended"
        return seconds

    def authorize(client, pin, *, wrong_pin=False, days=90, after_page=None, window="10 分鐘"):
        verifier = secrets.token_urlsafe(48)
        digest = hashlib.sha256(verifier.encode()).digest()
        params = dict(response_type="code", redirect_uri=CALLBACK, client_id=client, state=secrets.token_urlsafe(24),
                      code_challenge=base64.urlsafe_b64encode(digest).decode().rstrip("="),
                      code_challenge_method="S256", resource=origin + "/mcp", scope="rx.read")
        path = "/authorize?" + urlencode(params)
        request("/authorize?" + urlencode(dict(params, code_challenge_method="plain")), expected=(400, 403))
        request("/authorize?" + urlencode(dict(params, redirect_uri=CALLBACK + "/other")), expected=(400, 403))
        request("/authorize?" + urlencode(dict(params, resource=ORIGIN + "/different")), expected=(400,))
        request(path + "&state=duplicate", expected=(400,))
        headers, html = request(path)
        last_response(4, 200)
        assert pin.encode() not in html and b"claude.ai" in html
        assert f"{days} 天".encode() in html, f"expected {days} days on consent page"
        assert f"<strong>{window}</strong>".encode() in html, "wrong history duration on consent page"
        if after_page is not None:
            assert command(f"days {after_page}") == "1"
        page = Consent()
        page.feed(html.decode())
        assert page.inputs["request"] and not page.inputs["pin"]
        session = headers["Set-Cookie"]
        assert session.startswith("__Host-") and all(s in session for s in ("Secure", "HttpOnly", "SameSite=Lax"))
        browser = {"Origin": origin, "Cookie": session.split(";", 1)[0]}
        if wrong_pin:
            pin = str((int(pin[0]) + 1) % 10) + pin[1:]
        form = {"request": page.inputs["request"], "pin": pin}
        request("/authorize", form=form, headers={"Origin": origin}, expected=(403,))
        last_response(4, 403)
        request("/authorize", form=form, headers=dict(browser, Origin="https://unrelated.example.com"), expected=(403,))
        headers, _ = request("/authorize", form=form, headers=browser,
                             expected=(200, 400, 401, 403, 429) if wrong_pin else (302, 303))
        if wrong_pin:
            assert not headers.get("Location") and command("connected") == "0"
            return
        target = urlsplit(headers["Location"])
        assert target._replace(query="").geturl() == CALLBACK
        args = parse_qs(target.query)
        assert args["state"] == [params["state"]] and len(args["code"]) == 1
        assert not {"pin", "access_token", "refresh_token"}.intersection(args)
        request("/authorize", form=form, headers=browser, expected=(403,))
        return dict(grant_type="authorization_code", client_id=client, code=args["code"][0],
                    code_verifier=verifier, redirect_uri=CALLBACK, resource=origin + "/mcp")

    def register():
        fields = dict(client_name="Claude", redirect_uris=[CALLBACK], token_endpoint_auth_method="none",
                      grant_types=["authorization_code", "refresh_token"], response_types=["code"])
        request("/register", body=dict(fields, redirect_uris=[CALLBACK + "/other"]), expected=(400, 403))
        registration = document("/register", body=fields, expected=(201,))
        last_response(3, 201)
        assert registration["client_id"] and "client_secret" not in registration
        return registration["client_id"]

    assert not command("url") and command("remaining") == "0"
    last_response(0, 0)
    request("/mcp", body=INIT, expected=(403,))
    request("/.well-known/oauth-authorization-server", expected=(403,))
    for invalid in ("http://" + HOST, "https://user@" + HOST, RESOURCE + "?key=x", RESOURCE + "#fragment",
                    "https://127.0.0.1", "https://localhost", "https://a.local", ORIGIN + "/other", ORIGIN + ":8888"):
        assert command("publish " + invalid) == "0"
    assert command("publish " + RESOURCE) == "1" and command("url") == RESOURCE
    assert command("publish https://other.example.com") == "0" and command("url") == RESOURCE
    pin = command("pin")
    assert len(pin) == 10 and pin.isdigit() and command("connected") == "0"
    # An app readiness check must not look like a Claude connection attempt.
    # Its header affects diagnostics only. It cannot grant access to MCP data.
    check = {"X-NBeeTV-Check": "1", "Accept": "application/json, text/event-stream"}
    last_response(0, 0)
    headers, body = request("/mcp", body=INIT, headers=check, expected=(401,))
    assert 'resource_metadata="' + ORIGIN + '/.well-known/oauth-protected-resource/mcp"' in headers["WWW-Authenticate"]
    assert b"N0CALL" not in body and pin.encode() not in body
    last_response(0, 0)
    assert document("/.well-known/oauth-protected-resource/mcp", headers=check)["resource"] == RESOURCE
    discovery = document("/.well-known/oauth-authorization-server", headers=check)
    assert discovery["registration_endpoint"] == ORIGIN + "/register"
    request("/register", body={}, headers=check, expected=(400,))
    last_response(0, 0)
    assert command("connected") == "0"
    headers, body = request("/mcp", body=INIT, expected=(401,))
    last_response(1, 401)
    assert b"N0CALL" not in body and pin.encode() not in body
    assert 'resource_metadata="' + ORIGIN + '/.well-known/oauth-protected-resource' in headers["WWW-Authenticate"]
    for suffix in ("", "/mcp"):
        meta = document("/.well-known/oauth-protected-resource" + suffix)
        last_response(2, 200)
        assert meta["resource"] == RESOURCE and meta["authorization_servers"] == [ORIGIN]
    meta = document("/.well-known/oauth-authorization-server")
    assert meta["issuer"] == ORIGIN and "S256" in meta["code_challenge_methods_supported"]
    for key, path in (("authorization", "/authorize"), ("token", "/token"), ("registration", "/register")):
        assert meta[key + "_endpoint"] == ORIGIN + path

    request("/register", body={}, expected=(400,))
    request("/favicon.ico", expected=(404,))
    last_response(3, 400)
    client = register()
    request("/mcp", body=INIT, headers=check, token="invalid", expected=(401,))
    last_response(3, 201)
    authorize(client, pin, wrong_pin=True)
    grant = authorize(client, pin)
    assert document("/token", form=dict(grant, resource=ORIGIN + "/other"), expected=(400,))["error"] == "invalid_target"
    last_response(5, 400)
    tokens = document("/token", form=grant)
    last_response(5, 200)
    assert tokens["expires_in"] == 3600
    initial_lifetime = remaining(90)
    access = tokens["access_token"]
    assert tokens["token_type"].lower() == "bearer" and access
    assert command("connected") == "1" and not command("pin")
    plain = command("token")
    assert plain and plain != access
    local_info = document("/mcp", body=INIT, token=plain, plain=True)["result"]
    assert "Only query on request" in local_info["instructions"]
    assert "Poll list_received_images" not in local_info["instructions"]
    request("/mcp", body=INIT, token=access, plain=True, expected=(401,))
    last_response(5, 200)
    request("/mcp", body=INIT, token=plain, expected=(401,))
    last_response(1, 401)
    request("/mcp?access_token=invalid", body=INIT, expected=(404,))
    for bad_headers in ({"Origin": "https://unrelated.example.com"}, {"Host": "unrelated.example.com"},
                        {"X-Forwarded-Proto": "http"}):
        request("/mcp", body=INIT, token=access, headers=bad_headers, expected=(400, 403))
    assert command("rotate") == "1"
    info = document("/mcp", body=INIT, token=access)["result"]
    last_response(1, 200)
    assert info["serverInfo"]["name"] == "nbeetv" and "Poll list_received_images" not in info["instructions"]
    request("/mcp", body={"jsonrpc": "2.0", "method": "notifications/initialized"}, token=access, expected=(202,))
    subscribe = {"jsonrpc": "2.0", "id": 20, "method": "resources/subscribe", "params": {"uri": "nbeetv://rx/recent"}}
    refusal = document("/mcp", body=subscribe, token=access, expected=(200, 400))["error"]
    assert refusal["code"] == -32601 and "poll" not in refusal["message"].lower()
    local_refusal = document("/mcp", body=subscribe, token=command("token"), plain=True, expected=(200, 400))["error"]
    assert local_refusal["code"] == -32601 and "poll" not in local_refusal["message"].lower()

    request_ids = itertools.count(2)

    def rpc(method, **params):
        payload = {"jsonrpc": "2.0", "method": method, "id": next(request_ids), "params": params}
        return document("/mcp", body=payload, token=access, headers={"MCP-Protocol-Version": "2025-11-25"})["result"]

    def tool(name, **args):
        return rpc("tools/call", name=name, arguments=args)

    common = {"get_receiver_status", "list_received_images", "get_image"}
    wait = "wait_for_next_image"
    tools = rpc("tools/list")["tools"]
    assert {t["name"] for t in tools} == common | {wait}
    assert all(tool["annotations"]["readOnlyHint"] for tool in tools)
    listing = {"jsonrpc": "2.0", "method": "tools/list", "id": 2, "params": {}}
    local_tools = document("/mcp", body=listing, token=command("token"), plain=True)["result"]["tools"]
    assert {t["name"] for t in local_tools} == common
    direct = dict(listing, id=3, method="tools/call", params={"name": wait, "arguments": {"timeout_seconds": 1}})
    denied = document("/mcp", body=direct, token=command("token"), plain=True, expected=(200, 400))
    assert "error" in denied or denied["result"]["isError"]
    status = tool("get_receiver_status")["structuredContent"]
    assert status["synced"] and status["snr_db"] == 4.5 and status["cache_seconds"] == 600
    assert not status["notifications_enabled"]
    image, = tool("list_received_images")["structuredContent"]["images"]
    assert image["test"] and image["callsign"] == "N0CALL" and image["image_available"]
    png, = tool("get_image", image_id=image["image_id"])["content"]
    assert png["mimeType"] == "image/png" and base64.b64decode(png["data"], validate=True).startswith(b"\x89PNG\r\n\x1a\n")
    for invalid in (0, -1, 61, 1.5, True, "1", None):
        assert tool(wait, timeout_seconds=invalid)["isError"]
    assert tool(wait, timeout_seconds=1, extra=True)["isError"]
    assert command("waiting") == "0"
    started = time.monotonic()
    assert tool(wait, timeout_seconds=1)["structuredContent"]["event"] == "timeout"
    assert time.monotonic() - started >= 0.9 and command("waiting") == "0"

    def wait_until_armed(future):
        deadline = time.monotonic() + 3
        while command("waiting") != "1":
            assert not future.done() and time.monotonic() < deadline, "wait did not arm"
            time.sleep(0.01)

    def interrupt_wait(action):
        with ThreadPoolExecutor(max_workers=1) as pool:
            future = pool.submit(tool, wait)
            wait_until_armed(future)
            reply = command(action)
            assert command("waiting") == "0"
            try:
                future.result(timeout=3)
            except (http.client.RemoteDisconnected, ConnectionResetError, ConnectionAbortedError):
                pass
            else:
                raise AssertionError("revoked request unexpectedly got a reply")
            return reply

    def check_new_image(shared):
        # Only the fixture's private control pipe is used for synchronization.
        # The connector makes one blocking HTTP call, no repeated list requests.
        with ThreadPoolExecutor(max_workers=1) as pool:
            future = pool.submit(tool, wait, **({} if shared else {"timeout_seconds": 60}))
            wait_until_armed(future)
            if shared:
                command("revision")
                assert tool(wait, timeout_seconds=1)["isError"]
                assert not future.done() and command("waiting") == "1"
            new_id = command("new")
            result = future.result(timeout=5)
        assert command("waiting") == "0"
        data = result["structuredContent"]
        assert data["event"] == "image.received"
        row, = data["images"]
        assert row["image_id"] == new_id and row["mode"] == 2 and row["snr_db"] == 3.5
        assert row["test"] and row["image_available"] == shared
        if shared:
            assert row["callsign"] == "N0CALL"
            assert tool("get_image", image_id=new_id)["content"][0]["mimeType"] == "image/png"
        else:
            assert "callsign" not in row and "N0CALL" not in json.dumps(result)
            assert tool("get_image", image_id=new_id)["isError"]

    check_new_image(True)
    interrupt_wait("restrict")
    rows = tool("list_received_images")["structuredContent"]["images"]
    assert len(rows) == 2 and all("callsign" not in row and not row["image_available"] for row in rows)
    assert tool("get_image", image_id=image["image_id"])["isError"]
    check_new_image(False)

    refresh = dict(grant_type="refresh_token", refresh_token=tokens["refresh_token"], client_id=client, resource=RESOURCE)
    # A pending HTTP request cannot deliver metadata with a rotated access token.
    with ThreadPoolExecutor(max_workers=1) as pool:
        future = pool.submit(request, "/mcp", body=dict(direct, params={"name": wait, "arguments": {}}),
                             token=access, expected=(401,))
        wait_until_armed(future)
        replacement = document("/token", form=refresh)
        new_id = command("new")
        _, expired_body = future.result(timeout=3)
        assert new_id.encode() not in expired_body and b"image.received" not in expired_body
    assert replacement["refresh_token"] != refresh["refresh_token"]
    assert replacement["expires_in"] == 3600
    # The earlier one-second wait must still count after token rotation.
    assert remaining(90) < initial_lifetime
    request("/mcp", body=INIT, token=access, expected=(401,))
    access = replacement["access_token"]
    assert tool("get_receiver_status")["structuredContent"]["count"] == 4

    # Only the picture clock advances. The same grant stays active throughout.
    def status_of_cache():
        return tool("get_receiver_status")["structuredContent"]

    for minutes in (10, 30, 60, 360, 720, 1440):
        assert command(f"cache {minutes}") == "1"
        assert status_of_cache()["cache_seconds"] == minutes * 60
    for invalid in (-1, 0, 1, 11, 1441, 2147483647):
        assert command(f"cache {invalid}") == "0"
    assert status_of_cache()["cache_seconds"] == 86400
    command("share")
    photo = command("new")
    command("advance 599")
    lookup = dict(listing, id=4, method="tools/call", params={"name": "get_image", "arguments": {"image_id": photo}})
    status_query = dict(listing, id=5, method="tools/call", params={"name": "get_receiver_status", "arguments": {}})
    recent = dict(listing, id=6, method="resources/read", params={"uri": "nbeetv://rx/recent"})
    list_query = dict(listing, id=7, method="tools/call", params={"name": "list_received_images", "arguments": {}})
    plain = command("token")
    assert document("/mcp", body=lookup, token=plain, plain=True)["result"]["content"][0]["mimeType"] == "image/png"
    command("advance 1")
    local_queries = (status_query, list_query, recent, lookup)

    def check_local(replies):
        state, page, resource, denied = [reply["result"] for reply in replies]
        assert state["structuredContent"]["cache_seconds"] == 600 and state["structuredContent"]["count"] == 0
        assert page["structuredContent"]["images"] == []
        assert json.loads(resource["contents"][0]["text"])["images"] == []
        assert denied["isError"]

    check_local(document("/mcp", body=query, token=plain, plain=True) for query in local_queries)
    messages = (INIT, {"jsonrpc": "2.0", "method": "notifications/initialized"}, *local_queries)
    relay = subprocess.run([executable, "--stdio", name], input="".join(json.dumps(q) + "\n" for q in messages),
                           text=True, stdout=subprocess.PIPE, timeout=8, check=True)
    check_local(map(json.loads, relay.stdout.splitlines()[1:]))
    assert status_of_cache()["count"] == 5
    images = json.loads(rpc("resources/read", uri="nbeetv://rx/recent")["contents"][0]["text"])["images"]
    assert len(images) == 5 and images[-1]["image_id"] == photo
    # A later HQ revision gets its own lifetime, without duplicating the ID.
    command("revision")
    command("advance 85799")
    assert status_of_cache()["count"] == 5
    assert tool("get_image", image_id=photo)["content"][0]["mimeType"] == "image/png"
    command("advance 1")
    assert status_of_cache()["count"] == 1 and tool("get_image", image_id=photo)["isError"]
    assert tool("get_image", image_id="test-claude")["content"][0]["mimeType"] == "image/png"
    assert interrupt_wait("cache 10") == "1"
    assert command("cache 30") == "1" and status_of_cache()["count"] == 0
    command("new")
    command("advance 1800")
    assert command("cache 1440") == "1" and status_of_cache()["count"] == 0

    # Even with eviction, pagination can start before the oldest retained row.
    ids = [command("new") for _ in range(1025)]
    state = status_of_cache()
    assert state["count"] == state["cache_capacity"] == 1024 and tool("get_image", image_id=ids[0])["isError"]
    cursor = state["oldest_cursor"]
    seen = []
    for _ in range(16):
        page = tool("list_received_images", after_cursor=cursor, limit=64)["structuredContent"]
        assert not page["truncated"] and page["has_more"] == (len(seen) < 960)
        seen.extend(row["image_id"] for row in page["images"])
        cursor = page["next_cursor"]
    assert seen == ids[1:]
    print("Claude history: 10 min to 24 h, expiry, live changes, local isolation, HQ and 1,024 images passed")

    assert document("/token", form=grant, expected=(400,))["error"] == "invalid_grant"
    assert document("/token", form=refresh, expected=(400,))["error"] == "invalid_grant"
    assert interrupt_wait("renew") == "1" and command("connected") == "0"
    assert command("remaining") == "0"
    last_response(0, 0)
    request("/mcp", body=INIT, token=access, expected=(401,))
    refresh["refresh_token"] = replacement["refresh_token"]
    assert document("/token", form=refresh, expected=(400,))["error"] == "invalid_grant"
    fresh_pin = command("pin")
    assert fresh_pin and fresh_pin != pin
    grant = authorize(register(), fresh_pin, window="24 小時")
    assert command("cache 10") == "1"
    bad = dict(grant, code_verifier=secrets.token_urlsafe(48))
    assert document("/token", form=bad, expected=(400,))["error"] == "invalid_grant"
    assert document("/token", form=grant, expected=(400,))["error"] == "invalid_grant"
    assert command("connected") == "0"
    # A new browser session or client registration must not reset the attempt limit.
    assert command("renew") == "1"
    limited_pin = command("pin")
    for attempt in range(8):
        assert command("pin") == limited_pin
        authorize(register(), limited_pin, wrong_pin=True)
    assert not command("pin") and command("connected") == "0"

    # Turning off Claude discards extended history but keeps the local window.
    assert command("cache 1440") == "1"
    command("advance 601")
    recent_id = command("new")
    command("stop")
    assert command("cache 720") == "1"
    assert command("start") == "1" and command("publish " + origin) == "1"
    tokens = document("/token", form=authorize(register(), command("pin"), window="12 小時"))
    access = tokens["access_token"]
    state = status_of_cache()
    assert state["cache_seconds"] == 43200 and state["count"] == 1
    assert tool("get_image", image_id=recent_id)["content"][0]["mimeType"] == "image/png"
    assert tool("get_image", image_id=ids[-1])["isError"]
    assert command("cache 10") == "1"

    # The value shown on the consent page is binding, even if it changes before
    # POST and again before the token exchange. Later changes apply to new grants.
    assert command("days 7") == "1"
    for invalid in (-1, 0, 1, 8, 31, 91, 366, 2147483647):
        assert command(f"days {invalid}") == "0"
    for days, following in ((7, 30), (30, 90), (90, 365), (365, 7)):
        assert command("renew") == "1" and command("remaining") == "0"
        client = register()
        grant = authorize(client, command("pin"), days=days, after_page=365 if days == 7 else None)
        if days == 7:
            assert command("days 90") == "1"
        assert command("remaining") == "0"
        tokens = document("/token", form=grant)
        assert tokens["expires_in"] == 3600
        lifetime = remaining(days)
        assert command(f"days {following}") == "1" and command("days 180") == "0"
        lifetime = remaining(days, lifetime)
        refresh = dict(grant_type="refresh_token", refresh_token=tokens["refresh_token"],
                       client_id=client, resource=RESOURCE)
        rotated = document("/token", form=refresh)
        assert rotated["expires_in"] == 3600
        remaining(days, lifetime)
    print("Claude grant: default 90 days, 7/30/90/365, consent snapshot and one-hour access tokens passed")

    if sys.platform == "darwin":
        # Retain only the authorized web connector across a complete receiver teardown.
        assert command("days 365") == "1"
        assert command("renew") == "1"
        pin = command("pin")
        assert pin and command("restart") == "0" and command("pin") == pin
        client = register()
        grant = authorize(client, pin, days=365)
        assert command("restart") == "0"  # consent alone is not a completed grant
        tokens = document("/token", form=grant)
        access = tokens["access_token"]
        lifetime = remaining(365)
        assert command("days 7") == "1"
        assert tool(wait, timeout_seconds=1)["structuredContent"]["event"] == "timeout"
        plain = command("token")
        command("share")
        shared_id = command("new")
        assert tool("get_image", image_id=shared_id)["content"][0]["mimeType"] == "image/png"
        assert interrupt_wait("restart") == "1"
        assert remaining(365) < lifetime
        lifetime = remaining(365)
        assert command("url") == RESOURCE and command("connected") == "1" and not command("pin")
        assert command("token") != plain
        request("/mcp", body=INIT, token=plain, plain=True, expected=(401,))
        request("/mcp", body=INIT, token=access)
        request("/mcp", body=INIT, token=access, headers={"Host": "other.example.com"}, expected=(403,))
        status = tool("get_receiver_status")["structuredContent"]
        assert not status["images_allowed"] and not status["callsigns_allowed"] and status["count"] == 0
        assert tool("list_received_images")["structuredContent"]["images"] == []
        assert tool("get_image", image_id=shared_id)["isError"]
        check_new_image(False)

        refresh = dict(grant_type="refresh_token", refresh_token=tokens["refresh_token"],
                       client_id=client, resource=RESOURCE)
        rotated = document("/token", form=refresh)
        assert rotated["refresh_token"] != refresh["refresh_token"]
        assert rotated["expires_in"] == 3600
        lifetime = remaining(365, lifetime)
        assert command("restart") == "1"
        remaining(365, lifetime)
        request("/mcp", body=INIT, token=access, expected=(401,))
        assert document("/token", form=refresh, expected=(400,))["error"] == "invalid_grant"
        access = rotated["access_token"]
        assert tool("get_receiver_status")["structuredContent"]["count"] == 0
        assert command("renew") == "1" and command("restart") == "0"
        request("/mcp", body=INIT, token=access, expected=(401,))
        refresh["refresh_token"] = rotated["refresh_token"]
        assert document("/token", form=refresh, expected=(400,))["error"] == "invalid_grant"

        # A preference set before starting the listener applies on first use.
        # A Quick Tunnel may connect for one session but cannot persist a grant.
        command("stop")
        origin = "https://example.trycloudflare.com"
        assert command("days 30") == "1"
        assert command("start") == "1" and command("publish " + origin) == "1"
        tokens = document("/token", form=authorize(register(), command("pin"), days=30))
        assert command("connected") == "1" and command("restart") == "0"
        request("/mcp", body=INIT, token=tokens["access_token"])
        print("Claude restart: fixed origin and port, fresh cache, token refresh, revocation, temporary URL rejection passed")

    command("stop")
    assert not command("url") and not command("pin") and command("remaining") == "0"
    last_response(0, 0)
    assert document("/mcp", body=INIT, token=command("token"), plain=True)["result"]["serverInfo"]["name"] == "nbeetv"
    initialized = {"jsonrpc": "2.0", "method": "notifications/initialized"}
    commands = "".join(json.dumps(item) + "\n" for item in (INIT, initialized, listing, direct))
    relay = subprocess.run([executable, "--stdio", name], input=commands,
                           text=True, stdout=subprocess.PIPE, timeout=8, check=True)
    init, answer, denied = map(json.loads, relay.stdout.splitlines())
    assert init["result"]["capabilities"]["resources"]["subscribe"]
    assert {t["name"] for t in answer["result"]["tools"]} == common
    assert "error" in denied or denied["result"]["isError"]


def main():
    if not __debug__ or len(sys.argv) != 2:
        sys.exit("Usage: python3 claude_connector.py /path/to/nbtv_claude_fixture (assertions required)")
    with socket.socket() as a, socket.socket() as b:
        for sock in (a, b):
            sock.bind(("127.0.0.1", 0))
        port, local = a.getsockname()[1], b.getsockname()[1]
    name = "claude" + secrets.token_hex(8)
    with subprocess.Popen([sys.argv[1], name, str(port), str(local)], text=True,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE) as driver:
        exercise(sys.argv[1], name, driver, port, local)
    assert driver.returncode == 0
    print("Claude loopback: readiness, diagnostics, OAuth, PKCE, one-shot wait, read permissions, revocation, local HTTP and stdio passed")


if __name__ == "__main__":
    main()
