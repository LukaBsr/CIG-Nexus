import net from "node:net";

import { encodeFrame, extractFrames } from "../protocol/frame";

export class TcpClient {
	private readonly host: string;
	private readonly port: number;
	private socket: net.Socket | null = null;
	private buffer: Buffer = Buffer.alloc(0);
	private messageCallback: ((payload: Buffer) => void) | null = null;
	private closeCallback: (() => void) | null = null;
	private drainCallback: (() => void) | null = null;

	constructor(host: string, port: number) {
		this.host = host;
		this.port = port;
	}

	connect(): Promise<void> {
		return new Promise((resolve, reject) => {
			const socket = new net.Socket();
			this.socket = socket;

			socket.once("connect", () => {
				// Without this, a small frame waits until the server has
				// acknowledged the previous one (Nagle's algorithm).
				socket.setNoDelay(true);
				resolve();
			});

			socket.once("error", (error) => {
				socket.destroy();
				reject(error);
			});

			socket.on("data", (chunk) => {
				this.buffer = Buffer.concat([this.buffer, chunk]);
				let extracted: ReturnType<typeof extractFrames>;
				try {
					extracted = extractFrames(this.buffer);
				} catch (error) {
					// A bad length prefix means the stream can no longer be framed:
					// drop this connection (the close callback closes the browser side)
					// instead of letting the exception take down the whole process.
					console.error("Invalid frame from TCP server, closing connection:", error);
					socket.destroy();
					return;
				}
				const { frames, remaining } = extracted;
				this.buffer = remaining;

				if (this.messageCallback) {
					for (const frame of frames) {
						this.messageCallback(frame);
					}
				}
			});

			socket.on("drain", () => {
				if (this.drainCallback) {
					this.drainCallback();
				}
			});

			socket.on("close", () => {
				if (this.closeCallback) {
					this.closeCallback();
				}
			});

			socket.connect(this.port, this.host);
		});
	}

	/**
	 * Queues the payload as one frame. Returns false when the socket's write
	 * buffer is full: the caller should stop sending until onDrain. Nothing is
	 * ever refused, a closed connection drops the payload and returns true.
	 */
	send(payload: Buffer): boolean {
		if (!this.socket || this.socket.destroyed) {
			return true;
		}

		const frame = encodeFrame(payload);
		return this.socket.write(frame);
	}

	/** Stops reading from the server; TCP flow control then slows it down. */
	pause(): void {
		this.socket?.pause();
	}

	resume(): void {
		this.socket?.resume();
	}

	get isPaused(): boolean {
		return this.socket?.isPaused() ?? false;
	}

	onMessage(callback: (payload: Buffer) => void): void {
		this.messageCallback = callback;
	}

	onClose(callback: () => void): void {
		this.closeCallback = callback;
	}

	/** Called when everything queued by send() was written, after it returned false. */
	onDrain(callback: () => void): void {
		this.drainCallback = callback;
	}

	close(): void {
		if (!this.socket) {
			return;
		}

		this.socket.end();
		this.socket.destroy();
	}
}
