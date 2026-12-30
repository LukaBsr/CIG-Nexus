import net from "node:net";

import WebSocket, { WebSocketServer } from "ws";

import { extractFrames } from "../src/protocol/frame";
import { WsServer } from "../src/ws/WsServer";

// A stand-in for the C++ server: speaks the 4-byte-framed TCP protocol,
// records every payload it receives, and can push a payload back.
export class FakeTcpServer {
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

export function nextMessage(ws: WebSocket): Promise<string> {
  return new Promise((resolve, reject) => {
    ws.once("message", (data) => resolve(data.toString()));
    ws.once("error", reject);
  });
}

export function opened(ws: WebSocket): Promise<void> {
  return new Promise((resolve, reject) => {
    ws.once("open", () => resolve());
    ws.once("error", reject);
  });
}

export function closed(ws: WebSocket): Promise<void> {
  return new Promise((resolve) => {
    if (ws.readyState === WebSocket.CLOSED) {
      resolve();
      return;
    }
    ws.once("close", () => resolve());
  });
}

export function closeCode(ws: WebSocket): Promise<number> {
  return new Promise((resolve) => {
    ws.once("close", (code) => resolve(code));
  });
}

export async function startGateway(
  tcpPort: number,
  heartbeatIntervalMs?: number
): Promise<{ gateway: WebSocketServer; wsPort: number }> {
  const gateway = new WsServer({ wsPort: 0, tcpHost: "127.0.0.1", tcpPort, heartbeatIntervalMs }).start();
  await new Promise<void>((resolve) => gateway.once("listening", () => resolve()));
  return { gateway, wsPort: (gateway.address() as net.AddressInfo).port };
}

export async function stopGateway(gateway: WebSocketServer): Promise<void> {
  for (const client of gateway.clients) {
    client.terminate();
  }
  await new Promise<void>((resolve) => gateway.close(() => resolve()));
}

export async function waitFor(condition: () => boolean, timeoutMs = 2000): Promise<void> {
  const start = Date.now();
  while (!condition()) {
    if (Date.now() - start > timeoutMs) {
      throw new Error("timed out waiting for condition");
    }
    await new Promise((r) => setTimeout(r, 10));
  }
}
