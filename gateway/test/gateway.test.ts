import assert from "node:assert/strict";
import net from "node:net";
import { after, before, describe, it } from "node:test";

import WebSocket, { WebSocketServer } from "ws";

import { encodeFrame, extractFrames, MAX_FRAME_SIZE } from "../src/protocol/frame";
import { CLOSE_EMPTY_MESSAGE, CLOSE_MESSAGE_TOO_BIG, WsServer } from "../src/ws/WsServer";

// A stand-in for the C++ server: speaks the 4-byte-framed TCP protocol,
// records every payload it receives, and can push a payload back.
class FakeTcpServer {
  readonly received: string[] = [];
  readonly sockets: net.Socket[] = [];
  private readonly server: net.Server;

  constructor() {
    this.server = net.createServer((socket) => {
      this.sockets.push(socket);
      let buffer: Buffer = Buffer.alloc(0);
      socket.on("data", (chunk) => {
        buffer = Buffer.concat([buffer, chunk]);
        const { frames, remaining } = extractFrames(buffer);
        buffer = remaining;
        for (const frame of frames) {
          this.received.push(frame.toString());
        }
      });
      socket.on("error", () => {});
    });
  }

  listen(): Promise<number> {
    return new Promise((resolve) => {
      this.server.listen(0, "127.0.0.1", () => resolve((this.server.address() as net.AddressInfo).port));
    });
  }

  close(): Promise<void> {
    for (const s of this.sockets) {
      s.destroy();
    }
    return new Promise((resolve) => this.server.close(() => resolve()));
  }
}

function nextMessage(ws: WebSocket): Promise<string> {
  return new Promise((resolve, reject) => {
    ws.once("message", (data) => resolve(data.toString()));
    ws.once("error", reject);
  });
}

function opened(ws: WebSocket): Promise<void> {
  return new Promise((resolve, reject) => {
    ws.once("open", () => resolve());
    ws.once("error", reject);
  });
}

function closed(ws: WebSocket): Promise<void> {
  return new Promise((resolve) => {
    if (ws.readyState === WebSocket.CLOSED) {
      resolve();
      return;
    }
    ws.once("close", () => resolve());
  });
}

function closeCode(ws: WebSocket): Promise<number> {
  return new Promise((resolve) => {
    ws.once("close", (code) => resolve(code));
  });
}

async function startGateway(
  tcpPort: number,
  heartbeatIntervalMs?: number
): Promise<{ gateway: WebSocketServer; wsPort: number }> {
  const gateway = new WsServer({ wsPort: 0, tcpHost: "127.0.0.1", tcpPort, heartbeatIntervalMs }).start();
  await new Promise<void>((resolve) => gateway.once("listening", () => resolve()));
  return { gateway, wsPort: (gateway.address() as net.AddressInfo).port };
}

async function stopGateway(gateway: WebSocketServer): Promise<void> {
  for (const client of gateway.clients) {
    client.terminate();
  }
  await new Promise<void>((resolve) => gateway.close(() => resolve()));
}

async function waitFor(condition: () => boolean, timeoutMs = 2000): Promise<void> {
  const start = Date.now();
  while (!condition()) {
    if (Date.now() - start > timeoutMs) {
      throw new Error("timed out waiting for condition");
    }
    await new Promise((r) => setTimeout(r, 10));
  }
}

describe("gateway WebSocket <-> TCP bridge", () => {
  let tcp: FakeTcpServer;
  let tcpPort: number;
  let gateway: WebSocketServer;
  let wsPort: number;

  before(async () => {
    tcp = new FakeTcpServer();
    tcpPort = await tcp.listen();
    gateway = new WsServer({ wsPort: 0, tcpHost: "127.0.0.1", tcpPort }).start();
    await new Promise<void>((resolve) => gateway.once("listening", () => resolve()));
    wsPort = (gateway.address() as net.AddressInfo).port;
  });

  after(async () => {
    for (const client of gateway.clients) {
      client.terminate();
    }
    await new Promise<void>((resolve) => gateway.close(() => resolve()));
    await tcp.close();
  });

  it("frames a WebSocket text message onto the TCP connection unchanged", async () => {
    tcp.received.length = 0;
    const ws = new WebSocket(`ws://127.0.0.1:${wsPort}`);
    await opened(ws);

    const hello = '{"type":"HELLO","version":"0.1","client":"web"}';
    ws.send(hello);

    await waitFor(() => tcp.received.length === 1);
    assert.equal(tcp.received[0], hello);
    ws.close();
    await closed(ws);
  });

  it("forwards a framed TCP payload back to the browser as text", async () => {
    const socketsBefore = tcp.sockets.length;
    const ws = new WebSocket(`ws://127.0.0.1:${wsPort}`);
    await opened(ws);
    await waitFor(() => tcp.sockets.length === socketsBefore + 1);

    const reply = nextMessage(ws);
    tcp.sockets[tcp.sockets.length - 1].write(encodeFrame(Buffer.from('{"type":"WELCOME"}')));

    assert.equal(await reply, '{"type":"WELCOME"}');
    ws.close();
    await closed(ws);
  });

  it("closes the TCP side when the browser disconnects", async () => {
    const socketsBefore = tcp.sockets.length;
    const ws = new WebSocket(`ws://127.0.0.1:${wsPort}`);
    await opened(ws);
    await waitFor(() => tcp.sockets.length === socketsBefore + 1);
    const tcpSide = tcp.sockets[tcp.sockets.length - 1];
    const tcpClosed = new Promise<void>((resolve) => tcpSide.once("close", () => resolve()));

    ws.close();

    await tcpClosed;
  });

  it("closes the browser side when the TCP server disconnects", async () => {
    const socketsBefore = tcp.sockets.length;
    const ws = new WebSocket(`ws://127.0.0.1:${wsPort}`);
    await opened(ws);
    await waitFor(() => tcp.sockets.length === socketsBefore + 1);

    tcp.sockets[tcp.sockets.length - 1].destroy();

    await closed(ws);
  });
});

describe("gateway when the TCP server is unreachable", () => {
  it("sends GATEWAY_ERROR and closes the WebSocket", async () => {
    // Bind then release a port so nothing is listening on it.
    const probe = net.createServer();
    await new Promise<void>((resolve) => probe.listen(0, "127.0.0.1", () => resolve()));
    const deadPort = (probe.address() as net.AddressInfo).port;
    await new Promise<void>((resolve) => probe.close(() => resolve()));

    const gateway = new WsServer({ wsPort: 0, tcpHost: "127.0.0.1", tcpPort: deadPort }).start();
    await new Promise<void>((resolve) => gateway.once("listening", () => resolve()));
    const port = (gateway.address() as net.AddressInfo).port;

    const ws = new WebSocket(`ws://127.0.0.1:${port}`);
    const message = nextMessage(ws);
    const wsClosed = closed(ws);

    assert.deepEqual(JSON.parse(await message), {
      type: "GATEWAY_ERROR",
      message: "Unable to connect to server"
    });
    await wsClosed;

    await new Promise<void>((resolve) => gateway.close(() => resolve()));
  });
});

// Regressions for #111: before it, an empty or oversized browser message, or a
// bad length prefix from the server, threw inside an event listener and took
// the whole gateway process down.
describe("gateway transport limits", () => {
  let tcp: FakeTcpServer;
  let gateway: WebSocketServer;
  let wsPort: number;

  before(async () => {
    tcp = new FakeTcpServer();
    const tcpPort = await tcp.listen();
    ({ gateway, wsPort } = await startGateway(tcpPort));
  });

  after(async () => {
    await stopGateway(gateway);
    await tcp.close();
  });

  // Proves the process survived: a fresh connection still round-trips.
  async function assertGatewayStillForwards(): Promise<void> {
    tcp.received.length = 0;
    const ws = new WebSocket(`ws://127.0.0.1:${wsPort}`);
    await opened(ws);
    ws.send('{"type":"HELLO"}');
    await waitFor(() => tcp.received.length === 1);
    assert.equal(tcp.received[0], '{"type":"HELLO"}');
    ws.close();
    await closed(ws);
  }

  it("closes only that connection, with 1007, on an empty message", async () => {
    tcp.received.length = 0;
    const ws = new WebSocket(`ws://127.0.0.1:${wsPort}`);
    await opened(ws);
    const code = closeCode(ws);

    ws.send("");

    assert.equal(await code, CLOSE_EMPTY_MESSAGE);
    assert.equal(tcp.received.length, 0);
    await assertGatewayStillForwards();
  });

  it("closes only that connection, with 1009, on a message over the frame cap", async () => {
    tcp.received.length = 0;
    const ws = new WebSocket(`ws://127.0.0.1:${wsPort}`);
    ws.on("error", () => {});
    await opened(ws);
    const code = closeCode(ws);

    ws.send("a".repeat(MAX_FRAME_SIZE + 1));

    assert.equal(await code, CLOSE_MESSAGE_TOO_BIG);
    assert.equal(tcp.received.length, 0);
    await assertGatewayStillForwards();
  });

  it("forwards a message of exactly the frame cap", async () => {
    tcp.received.length = 0;
    const ws = new WebSocket(`ws://127.0.0.1:${wsPort}`);
    await opened(ws);

    ws.send("a".repeat(MAX_FRAME_SIZE));

    await waitFor(() => tcp.received.length === 1);
    assert.equal(tcp.received[0].length, MAX_FRAME_SIZE);
    ws.close();
    await closed(ws);
  });

  it("closes the browser side when the server sends an invalid length prefix", async () => {
    const socketsBefore = tcp.sockets.length;
    const ws = new WebSocket(`ws://127.0.0.1:${wsPort}`);
    await opened(ws);
    await waitFor(() => tcp.sockets.length === socketsBefore + 1);

    // A zero length can never be framed; the stream is unrecoverable.
    tcp.sockets[tcp.sockets.length - 1].write(Buffer.from([0, 0, 0, 0]));

    await closed(ws);
    await assertGatewayStillForwards();
  });
});

describe("gateway heartbeat", () => {
  let tcp: FakeTcpServer;
  let gateway: WebSocketServer;
  let wsPort: number;

  before(async () => {
    tcp = new FakeTcpServer();
    const tcpPort = await tcp.listen();
    ({ gateway, wsPort } = await startGateway(tcpPort, 50));
  });

  after(async () => {
    await stopGateway(gateway);
    await tcp.close();
  });

  it("terminates a connection that stops answering pings, and its TCP side", async () => {
    const socketsBefore = tcp.sockets.length;
    // autoPong: false simulates a half-open peer that never answers.
    const ws = new WebSocket(`ws://127.0.0.1:${wsPort}`, { autoPong: false });
    await opened(ws);
    await waitFor(() => tcp.sockets.length === socketsBefore + 1);
    const tcpSide = tcp.sockets[tcp.sockets.length - 1];
    const tcpClosed = new Promise<void>((resolve) => tcpSide.once("close", () => resolve()));

    await closed(ws);
    await tcpClosed;
  });

  it("keeps a connection that answers pings", async () => {
    const ws = new WebSocket(`ws://127.0.0.1:${wsPort}`);
    await opened(ws);

    // Several heartbeat intervals.
    await new Promise((r) => setTimeout(r, 300));

    assert.equal(ws.readyState, WebSocket.OPEN);
    ws.close();
    await closed(ws);
  });
});
