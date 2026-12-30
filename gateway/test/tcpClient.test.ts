import assert from "node:assert/strict";
import net from "node:net";
import { it } from "node:test";

import { TcpClient } from "../src/tcp/TcpClient";
import { FakeTcpServer, waitFor } from "./helpers";

it("disables Nagle's algorithm on the established connection to the server", async (t) => {
  // Node has no getter for the option, so this watches the call that sets it.
  const setNoDelay = t.mock.method(net.Socket.prototype, "setNoDelay");
  const tcp = new FakeTcpServer();
  const client = new TcpClient("127.0.0.1", await tcp.listen());
  t.after(async () => {
    client.close();
    await tcp.close();
  });

  await client.connect();
  await waitFor(() => tcp.sockets.length === 1);

  assert.equal(setNoDelay.mock.callCount(), 1);
  const [call] = setNoDelay.mock.calls;
  assert.deepEqual(call.arguments, [true]);
  const socket = call.this as net.Socket;
  assert.equal(socket.localPort, tcp.sockets[0].remotePort, "set on the client's own socket");
  assert.equal(socket.readyState, "open");
});
