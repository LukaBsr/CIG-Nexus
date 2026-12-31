#include "RequestGate.hpp"

#include <algorithm>
#include <stdexcept>

namespace {

std::pair<int, std::uint32_t> connectionKey(ConnectionId connection) {
    return {connection.fd, connection.generation};
}

// Two places in one queue would make a request wait for itself.
std::vector<RequestKey> mergeDuplicates(std::vector<RequestKey> keys) {
    std::vector<RequestKey> merged;
    for (RequestKey& key : keys) {
        const auto same = std::find_if(merged.begin(), merged.end(),
                                       [&key](const RequestKey& k) { return k.name == key.name; });
        if (same == merged.end()) {
            merged.push_back(std::move(key));
        } else if (key.mode == KeyMode::Exclusive) {
            same->mode = KeyMode::Exclusive;
        }
    }
    return merged;
}

} // namespace

RequestGate::Entry RequestGate::enter(RequestId id, ConnectionId connection,
                                      std::vector<RequestKey> keys, Clock::time_point taken_at) {
    if (requests_.contains(id)) {
        throw std::invalid_argument("RequestGate: request id already in use");
    }
    if (!by_connection_.try_emplace(connectionKey(connection), id).second) {
        return Entry::ConnectionBusy;
    }

    Request request{connection, mergeDuplicates(std::move(keys)), taken_at, 0, State::Running};
    for (const RequestKey& key : request.keys) {
        Queue& queue = queues_[key.name];
        // An admitted shared place at the back means that all are shared.
        const bool admitted =
            queue.empty() || (key.mode == KeyMode::Shared && queue.back().mode == KeyMode::Shared &&
                              queue.back().admitted);
        queue.push_back({id, key.mode, admitted});
        if (!admitted) {
            ++request.missing_keys;
        }
    }

    const bool granted = request.missing_keys == 0;
    if (!granted) {
        request.state = State::Waiting;
    }
    requests_.emplace(id, std::move(request));
    return granted ? Entry::Granted : Entry::Waiting;
}

std::optional<RequestGate::Ready> RequestGate::takeReady(Clock::time_point now) {
    if (ready_.empty()) {
        return std::nullopt;
    }
    const RequestId id = ready_.front();
    ready_.pop_front();

    Request& request = requests_.at(id);
    const Ready ready{id, request.connection, now - request.taken_at > kMaxWait};
    if (ready.expired) {
        remove(id);
    } else {
        request.state = State::Running;
    }
    return ready;
}

void RequestGate::release(RequestId id) {
    const auto it = requests_.find(id);
    if (it != requests_.end() && it->second.state == State::Running) {
        remove(id);
    }
}

void RequestGate::closeConnection(ConnectionId connection) {
    const auto it = by_connection_.find(connectionKey(connection));
    if (it == by_connection_.end()) {
        return;
    }
    const RequestId id = it->second;
    const State state = requests_.at(id).state;
    if (state == State::Running) {
        return;
    }
    if (state == State::Ready) {
        std::erase(ready_, id);
    }
    remove(id);
}

bool RequestGate::empty() const {
    return requests_.empty() && queues_.empty() && by_connection_.empty() && ready_.empty();
}

void RequestGate::remove(RequestId id) {
    const auto it = requests_.find(id);
    const Request request = std::move(it->second);
    requests_.erase(it);
    by_connection_.erase(connectionKey(request.connection));

    for (const RequestKey& key : request.keys) {
        const auto queue_it = queues_.find(key.name);
        Queue& queue = queue_it->second;
        std::erase_if(queue, [id](const Place& place) { return place.request == id; });
        if (queue.empty()) {
            queues_.erase(queue_it);
        } else {
            admitFront(queue);
        }
    }
}

void RequestGate::admitFront(Queue& queue) {
    for (std::size_t i = 0; i < queue.size(); ++i) {
        Place& place = queue[i];
        if (place.mode == KeyMode::Exclusive && i > 0) {
            return;
        }
        if (!place.admitted) {
            place.admitted = true;
            Request& request = requests_.at(place.request);
            if (--request.missing_keys == 0) {
                request.state = State::Ready;
                ready_.push_back(place.request);
            }
        }
        if (place.mode == KeyMode::Exclusive) {
            return;
        }
    }
}
