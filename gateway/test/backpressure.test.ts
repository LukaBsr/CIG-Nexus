import assert from "node:assert/strict";
import net from "node:net";
import { after, afterEach, before, describe, it } from "node:test";

import WebSocket, { WebSocketServer } from "ws";

import { encodeFrame } from "../src/protocol/frame";
import { TcpClient } from "../src/tcp/TcpClient";
import { WS_PAUSE_TCP_AT, WS_RESUME_TCP_AT } from "../src/ws/WsServer";
import { closed, FakeTcpServer, opened, startGateway, stopGateway, waitFor } from "./helpers";

const MESSAGE_SIZE = 64 * 1024;
// More than the kernel socket buffers on the path can absorb.
const MAX_MESSAGES = 4096; // 256 MiB

// The index comes first, so that a lost or reordered message is visible.
function numbered(index: number): string {
  return `${index}:`.padEnd(MESSAGE_SIZE, "x");
}

function indexOf(message: string): number {
  return Number.parseInt(message, 10);
}

function sequence(length: number): number[] {
  return Array.from({ length }, (_, i) => i);
}

// Sends one message at a time, as fast as `unsent` returns to zero, until it
// stays above zero for 500 ms: the pressure has reached the sender. Returns
// the number of messages sent, or fails if everything was swallowed.
async function sendUntilBlocked(
  send: (message: string) => void,
  unsent: () => number,
  onProgress: () => void = () => {}
): Promise<number> {
  for (let sent = 0; sent < MAX_MESSAGES; ) {
    send(numbered(sent++));
    const since = Date.now();
    while (unsent() > 0) {
      onProgress();
      if (Date.now() - since > 500) {
        return sent;
      }
      await new Promise((r) => setImmediate(r));
    }
    onProgress();
  }
  throw new Error("the sender was never slowed down");
}

describe("gateway backpressure", () => {
  let tcp: FakeTcpServer;
  let gateway: WebSocketServer;
  let wsPort: number;
  const browsers: WebSocket[] = [];

  before(async () => {
    tcp = new FakeTcpServer();
    ({ gateway, wsPort } = await startGateway(await tcp.listen()));
  });

  afterEach(async () => {
    for (const browser of browsers.splice(0)) {
      browser.terminate();
    }
    await waitFor(() => gateway.clients.size === 0);
  });

  after(async () => {
    await stopGateway(gateway);
    await tcp.close();
  });

  // One connection, seen from its three ends.
  async function connect(): Promise<{ browser: WebSocket; bridge: WebSocket; server: net.Socket }> {
    tcp.received.length = 0;
    const socketsBefore = tcp.sockets.length;
    const browser = new WebSocket(`ws://127.0.0.1:${wsPort}`);
    browsers.push(browser);
    await opened(browser);
    await waitFor(() => tcp.sockets.length === socketsBefore + 1);
    const [bridge] = gateway.clients;
    return { browser, bridge, server: tcp.sockets[socketsBefore] };
  }

  it("stops reading from the server while the browser does not read, then delivers everything", async () => {
    const { browser, bridge, server } = await connect();
    const received: number[] = [];
    browser.on("message", (data) => received.push(indexOf(data.toString())));
    browser.pause();

    let highest = 0;
    const sent = await sendUntilBlocked(
      (message) => server.write(encodeFrame(Buffer.from(message))),
      () => server.writableLength,
      () => (highest = Math.max(highest, bridge.bufferedAmount))
    );

    // One read brings at most 64 KiB, so at most two messages end in it.
    assert.ok(highest >= WS_PAUSE_TCP_AT, `paused too early, at ${highest} bytes`);
    assert.ok(highest <= WS_PAUSE_TCP_AT + 2 * (MESSAGE_SIZE + 16), `buffered ${highest} bytes`);
    assert.ok(bridge.bufferedAmount > WS_RESUME_TCP_AT);
    assert.equal(bridge.isPaused, false, "the other direction is not affected");

    browser.resume();

    await waitFor(() => received.length === sent, 5000);
    assert.deepEqual(received, sequence(sent));
    assert.equal(server.writableLength, 0);
    assert.equal(bridge.bufferedAmount, 0);
  });

  it("stops reading from the browser while the server does not read, then delivers everything", async () => {
    const { browser, bridge, server } = await connect();
    server.pause();

    const sent = await sendUntilBlocked(
      (message) => browser.send(message),
      () => browser.bufferedAmount
    );

    assert.equal(bridge.isPaused, true);
    // The other direction is not affected.
    const reply = new Promise<string>((resolve) => browser.once("message", (d) => resolve(d.toString())));
    server.write(encodeFrame(Buffer.from('{"type":"WELCOME"}')));
    assert.equal(await reply, '{"type":"WELCOME"}');

    server.resume();

    await waitFor(() => tcp.received.length === sent, 5000);
    assert.deepEqual(tcp.received.map(indexOf), sequence(sent));
    assert.equal(bridge.isPaused, false);
  });

  it("closes the browser side when the server disconnects while the WebSocket is paused", async () => {
    const { browser, bridge, server } = await connect();
    server.pause();
    await sendUntilBlocked(
      (message) => browser.send(message),
      () => browser.bufferedAmount
    );
    assert.equal(bridge.isPaused, true);

    server.destroy();

    await closed(browser);
  });
});

describe("gateway heartbeat under backpressure", () => {
  const HEARTBEAT_MS = 100;
  let tcp: FakeTcpServer;
  let gateway: WebSocketServer;
  let wsPort: number;

  before(async () => {
    tcp = new FakeTcpServer();
    ({ gateway, wsPort } = await startGateway(await tcp.listen(), HEARTBEAT_MS));
  });

  after(async () => {
    await stopGateway(gateway);
    await tcp.close();
  });

  it("keeps a browser whose pongs it cannot read because the server is slow", async () => {
    const browser = new WebSocket(`ws://127.0.0.1:${wsPort}`);
    await opened(browser);
    await waitFor(() => tcp.sockets.length === 1);
    const [bridge] = gateway.clients;
    tcp.sockets[0].pause();
    const sent = await sendUntilBlocked(
      (message) => browser.send(message),
      () => browser.bufferedAmount
    );

    // Several heartbeat intervals without a readable pong.
    await new Promise((r) => setTimeout(r, 5 * HEARTBEAT_MS));
    assert.equal(bridge.isPaused, true);
    assert.equal(browser.readyState, WebSocket.OPEN);

    tcp.sockets[0].resume();
    await waitFor(() => tcp.received.length === sent, 5000);
    await new Promise((r) => setTimeout(r, 3 * HEARTBEAT_MS));
    assert.equal(browser.readyState, WebSocket.OPEN);
    browser.close();
    await closed(browser);
  });

  it("terminates a browser that sends pongs but takes no data, and its TCP side", async () => {
    const socketsBefore = tcp.sockets.length;
    const browser = new WebSocket(`ws://127.0.0.1:${wsPort}`);
    browser.on("error", () => {});
    await opened(browser);
    await waitFor(() => tcp.sockets.length === socketsBefore + 1);
    const server = tcp.sockets[socketsBefore];
    const serverClosed = new Promise<void>((resolve) => server.once("close", () => resolve()));
    const pongs = setInterval(() => browser.pong(), HEARTBEAT_MS / 5);
    browser.pause();

    // Far more than the kernel buffers hold, so the TCP side stays paused.
    for (let i = 0; i < MAX_MESSAGES / 4; i++) {
      server.write(encodeFrame(Buffer.from(numbered(i))));
    }

    await serverClosed;
    assert.equal(gateway.clients.size, 0);
    clearInterval(pongs);
    browser.terminate();
  });
});

describe("TcpClient backpressure", () => {
  it("reports a full write buffer, and the drain once the server reads again", async () => {
    const tcp = new FakeTcpServer();
    const client = new TcpClient("127.0.0.1", await tcp.listen());
    let drains = 0;
    client.onDrain(() => drains++);
    await client.connect();
    await waitFor(() => tcp.sockets.length === 1);
    assert.equal(client.send(Buffer.from("small")), true);
    tcp.sockets[0].pause();

    let sent = 1;
    await sendUntilBlocked(
      (message) => {
        drains = client.send(Buffer.from(message)) ? 1 : 0;
        sent++;
      },
      () => (drains === 0 ? 1 : 0)
    );
    assert.equal(drains, 0);

    tcp.sockets[0].resume();

    await waitFor(() => drains === 1 && tcp.received.length === sent);
    client.close();
    assert.equal(client.send(Buffer.from("late")), true, "a closed connection has nothing to wait for");
    await tcp.close();
  });
});
