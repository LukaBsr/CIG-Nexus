// The JOIN_GUILD requests this tab sent and has no answer to yet, oldest
// first, as pure functions so they are testable without React.
//
// GUILD_JOINED also reaches a tab that did not ask for it: when an officer
// approves the user's join request, or when the user joins or creates a
// guild in another tab (shared/protocol/README.md). Only a join requested
// here may change which guild this tab shows.
export type PendingJoins = readonly string[];

export function requestJoin(pending: PendingJoins, guildId: string): PendingJoins {
  return [...pending, guildId];
}

// GUILD_JOINED arrived. `requestedHere` is whether this tab asked for it.
export function resolveJoined(
  pending: PendingJoins,
  guildId: string
): { pending: PendingJoins; requestedHere: boolean } {
  const index = pending.indexOf(guildId);
  if (index === -1) {
    return { pending, requestedHere: false };
  }
  return { pending: pending.filter((_, i) => i !== index), requestedHere: true };
}

// An ERROR answering a JOIN_GUILD arrived. It does not name the guild, but
// requests on one connection are answered in order, so it is the oldest.
export function resolveFailed(pending: PendingJoins): PendingJoins {
  return pending.slice(1);
}
