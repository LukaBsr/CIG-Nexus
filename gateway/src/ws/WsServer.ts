import WebSocket, { WebSocketServer } from "ws";

import { MAX_FRAME_SIZE } from "../protocol/frame";
import { TcpClient } from "../tcp/TcpClient";

/** Default interval between heartbeat pings; a connection that misses one full interval is terminated. */
export const DEFAULT_HEARTBEAT_INTERVAL_MS = 30_000;

/**
 * Backpressure towards the server: TCP reads stop when this many bytes wait to
 * be sent to the browser, and restart at WS_RESUME_TCP_AT or less. Chosen with
 * the server's limits, see docs/architecture/gateway-transport.md, "Backpressure".
 */
export const WS_PAUSE_TCP_AT = 256 * 1024;
export const WS_RESUME_TCP_AT = 64 * 1024;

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

/** What the heartbeat looks at for one connection. */
type Liveness = {
	tcp: TcpClient;
	/** A pong arrived since the last ping. */
	alive: boolean;
	/** TCP reads were paused at the last ping and have not resumed since. */
	undrained: boolean;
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

		const livenessOf = new WeakMap<WebSocket, Liveness>();
		const heartbeat = setInterval(() => {
			for (const ws of server.clients) {
				const liveness = livenessOf.get(ws);
				if (!liveness) {
					continue;
				}
				// No pong since the last ping: half-open connection. While the
				// gateway is not reading the WebSocket it cannot see the pong.
				const missedPong = !liveness.alive && !ws.isPaused;
				if (missedPong || liveness.undrained) {
					ws.terminate();
					continue;
				}
				liveness.alive = false;
				liveness.undrained = liveness.tcp.isPaused;
				ws.ping();
			}
		}, this.options.heartbeatIntervalMs ?? DEFAULT_HEARTBEAT_INTERVAL_MS);
		server.on("close", () => clearInterval(heartbeat));

		server.on("connection", (ws, req) => {
			const tcp = new TcpClient(this.options.tcpHost, this.options.tcpPort);
			const liveness: Liveness = { tcp, alive: true, undrained: false };
			let closed = false;

			console.log("Ws connection from:", req.url);
			livenessOf.set(ws, liveness);
			ws.on("pong", () => {
				liveness.alive = true;
			});

			const resumeWs = () => {
				if (ws.isPaused) {
					// Pongs were unreadable until now: allow one full interval.
					liveness.alive = true;
					ws.resume();
				}
			};

			const resumeTcpIfDrained = () => {
				if (tcp.isPaused && ws.bufferedAmount <= WS_RESUME_TCP_AT) {
					liveness.undrained = false;
					tcp.resume();
				}
			};

			const closeBoth = (code?: number, reason?: string) => {
				if (closed) {
					return;
				}

				closed = true;
				tcp.close();
				// The closing handshake needs the browser's close frame.
				resumeWs();
				ws.close(code, reason);
			};

			tcp.onMessage((payload) => {
				if (ws.readyState !== WebSocket.OPEN) {
					return;
				}

				ws.send(payload.toString(), resumeTcpIfDrained);
				if (ws.bufferedAmount >= WS_PAUSE_TCP_AT) {
					tcp.pause();
				}
			});

			tcp.onDrain(resumeWs);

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
					if (!tcp.send(message)) {
						ws.pause();
					}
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
