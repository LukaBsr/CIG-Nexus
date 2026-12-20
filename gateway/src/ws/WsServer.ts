import WebSocket, { WebSocketServer } from "ws";

import { MAX_FRAME_SIZE } from "../protocol/frame";
import { TcpClient } from "../tcp/TcpClient";

/** Default interval between heartbeat pings; a connection that misses one full interval is terminated. */
export const DEFAULT_HEARTBEAT_INTERVAL_MS = 30_000;

/** WebSocket close code for an empty message (RFC 6455 §7.4.1, 1007: inconsistent payload). */
export const CLOSE_EMPTY_MESSAGE = 1007;
/** WebSocket close code for a message over the frame cap (RFC 6455 §7.4.1, 1009: too big). */
export const CLOSE_MESSAGE_TOO_BIG = 1009;
/** WebSocket close code when the gateway cannot forward a message (RFC 6455 §7.4.1, 1011). */
export const CLOSE_INTERNAL_ERROR = 1011;

type WsServerOptions = {
	wsPort: number;
	tcpHost: string;
	tcpPort: number;
	/** Interval between heartbeat pings, in ms. Defaults to DEFAULT_HEARTBEAT_INTERVAL_MS. */
	heartbeatIntervalMs?: number;
};

export class WsServer {
	private readonly options: WsServerOptions;

	constructor(options: WsServerOptions) {
		this.options = options;
	}

	start(): WebSocketServer {
		// maxPayload makes `ws` reject anything over the TCP frame cap with close
		// code 1009 before it reaches the bridge.
		const server = new WebSocketServer({
			port: this.options.wsPort,
			maxPayload: MAX_FRAME_SIZE
		});
		console.log(`WebSocket gateway listening on port ${this.options.wsPort}`);

		const alive = new WeakMap<WebSocket, boolean>();
		const heartbeat = setInterval(() => {
			for (const ws of server.clients) {
				if (alive.get(ws) === false) {
					// No pong since the last ping: half-open connection.
					ws.terminate();
					continue;
				}
				alive.set(ws, false);
				ws.ping();
			}
		}, this.options.heartbeatIntervalMs ?? DEFAULT_HEARTBEAT_INTERVAL_MS);
		server.on("close", () => clearInterval(heartbeat));

		server.on("connection", (ws, req) => {
			const tcp = new TcpClient(this.options.tcpHost, this.options.tcpPort);
			let closed = false;

			console.log("Ws connection from:", req.url);
			alive.set(ws, true);
			ws.on("pong", () => alive.set(ws, true));

			const closeBoth = (code?: number, reason?: string) => {
				if (closed) {
					return;
				}

				closed = true;
				tcp.close();
				ws.close(code, reason);
			};

			tcp.onMessage((payload) => {
				if (ws.readyState !== WebSocket.OPEN) {
					return;
				}

				ws.send(payload.toString());
			});

			tcp.onClose(() => {
				closeBoth();
			});

			ws.on("message", (data) => {
				const message = Buffer.from(
					typeof data === "string" ? data : (data as Buffer).toString()
				);

				// Transport limits only: the frame format cannot carry an empty or
				// oversized payload. Anything else is the server's to validate.
				if (message.length === 0) {
					closeBoth(CLOSE_EMPTY_MESSAGE, "Empty message");
					return;
				}
				if (message.length > MAX_FRAME_SIZE) {
					closeBoth(CLOSE_MESSAGE_TOO_BIG, "Message too big");
					return;
				}

				try {
					tcp.send(message);
				} catch (error) {
					console.error("Failed to forward message to TCP:", error);
					closeBoth(CLOSE_INTERNAL_ERROR, "Gateway error");
				}
			});

			ws.on("close", () => {
				closeBoth();
			});

			ws.on("error", () => {
				closeBoth();
			});

			tcp
				.connect()
				.catch(() => {
					if (ws.readyState === WebSocket.OPEN) {
						ws.send(
							JSON.stringify({
								type: "GATEWAY_ERROR",
								message: "Unable to connect to server"
							})
						);
					}

					closeBoth();
				});
		});

		return server;
	}
}
