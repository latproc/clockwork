/*
    Copyright (C) 2012 Martin Leadbeater, Michael O'Connor

    This file is part of Latproc

    Latproc is free software; you can redistribute it and/or
    modify it under the terms of the GNU General Public License
    as published by the Free Software Foundation; either version 2
    of the License, or (at your option) any later version.

    Latproc is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with Latproc; if not, write to the Free Software
    Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
*/

#include "SyncRemoteStatesAction.h"
#include "Channel.h"
#include "DebugExtra.h"
#include "IOComponent.h"
#include "Logger.h"
#include "MachineInstance.h"
#include "MessageEncoding.h"
#include "MessageLog.h"

Action *SyncRemoteStatesActionTemplate::factory(MachineInstance *mi) {
    return new SyncRemoteStatesAction(mi, *this);
}

class SyncRemoteStatesActionInternals {
  public:
    std::list<std::string> messages; // encoded messages (free() required on completion)
    MessageHeader header;
    std::list<std::string>::iterator *iter;
    Channel *chn;
    zmq::socket_t *sock;

    std::string sockurl;

    enum MessageState { e_sending, e_receiving, e_done } message_state;
    enum ProcessState { ps_init, ps_sending_messages, ps_waiting_ack } process_state;
    // False for a periodic picture refresh on an already ACTIVE channel.
    bool advance_handshake;

    SyncRemoteStatesActionInternals()
        : header(MessageHeader::SOCK_CW, MessageHeader::SOCK_CHAN, false), iter(0), chn(0), sock(0),
          message_state(e_sending), process_state(ps_init), advance_handshake(true) {
        //(ChannelInternals::SOCK_CHAN, ChannelInternals::SOCK_CHAN, true);
    }
};

SyncRemoteStatesActionTemplate::SyncRemoteStatesActionTemplate(Channel *channel, zmq::socket_t *s,
                                                               bool advance_handshake)
    : chn(channel), sock(s), advance_handshake_(advance_handshake) {}

SyncRemoteStatesAction::SyncRemoteStatesAction(MachineInstance *mi,
                                               SyncRemoteStatesActionTemplate &t)
    : Action(mi) {
    internals = new SyncRemoteStatesActionInternals;
    internals->sock = t.sock;
    internals->chn = t.chn;
    internals->advance_handshake = t.advance_handshake_;
}

Action::Status SyncRemoteStatesAction::execute() {
    char buf[200];
    Channel *chn = dynamic_cast<Channel *>(owner);
    if (internals->process_state == SyncRemoteStatesActionInternals::ps_init) {
        owner->start(this);
        status = Running;
        internals->process_state = SyncRemoteStatesActionInternals::ps_sending_messages;
        if (chn->syncRemoteStates(internals->messages)) {
            internals->iter = new std::list<std::string>::iterator(internals->messages.begin());
            if (*internals->iter != internals->messages.end()) {
                internals->message_state = SyncRemoteStatesActionInternals::e_sending;
            }
            else {
                internals->message_state = SyncRemoteStatesActionInternals::e_done;
            }
        }
        else {
            status = Failed;
            error_str = "Failed to sync";
            owner->stop(this);
            return status;
        }
    }

    if (internals->process_state == SyncRemoteStatesActionInternals::ps_sending_messages) {
        if (*internals->iter == internals->messages.end()) {
            internals->message_state = SyncRemoteStatesActionInternals::e_done;
        }
        if (internals->message_state == SyncRemoteStatesActionInternals::e_sending) {
                std::string current_message = *(*internals->iter);

            internals->header.needReply(false);
            internals->header.start_time = microsecs();
            safeSend(*internals->sock, current_message, internals->header);
            *internals->iter = internals->messages.erase(*internals->iter);
            internals->message_state = SyncRemoteStatesActionInternals::e_receiving;
            // skip receiving temporarily
            internals->message_state = SyncRemoteStatesActionInternals::e_done;
        }
        else if (internals->message_state == SyncRemoteStatesActionInternals::e_receiving) {
            char *repl = nullptr;
            size_t len;
            if (safeRecv(*internals->sock, &repl, &len, false, 0, internals->header)) {
                internals->message_state = SyncRemoteStatesActionInternals::e_done;
                delete[] repl;
            }
            else {
                return Running;
            }
        }
        if (internals->message_state == SyncRemoteStatesActionInternals::e_done) {
            if (*internals->iter != internals->messages.end()) {
                internals->message_state = SyncRemoteStatesActionInternals::e_sending;
            }
            else {
                if (internals->iter) {
                    delete internals->iter;
                    internals->iter = 0;
                }
            }
            if (!internals->iter) { // finished sending messages
                if (internals->process_state ==
                    SyncRemoteStatesActionInternals::ps_sending_messages) {
                    if (!internals->advance_handshake) {
                        // Periodic picture refresh: everything was sent with
                        // needReply(false), so there is no handshake to finish
                        // and no ack to wait for. Sending "done" here would ask
                        // a peer that is already ACTIVE for a reply it has no
                        // reason to send, and leave this action Running.
                        status = Complete;
                        result_str = "OK";
                        owner->stop(this);
                        return status;
                    }
                    internals->header.dest = MessageHeader::SOCK_CTRL;
                    internals->header.source = MessageHeader::SOCK_CTRL;
                    internals->header.needReply(true);
                    internals->header.start_time = microsecs();
                    safeSend(*internals->sock, "done", 4, internals->header);
                    internals->process_state = SyncRemoteStatesActionInternals::ps_waiting_ack;
                }
            }
        }
    }
    else if (internals->process_state == SyncRemoteStatesActionInternals::ps_waiting_ack) {
        char *ack = nullptr;
        size_t len;
        if (safeRecv(*internals->sock, &ack, &len, false, 0, internals->header)) {
            DBG_CHANNELS << "channel " << chn->getName() << " got " << ack << " from server\n";
            status = Complete;
            result_str = (const char *)ack; // force a new allocation
            delete[] ack;
            owner->stop(this);

            // execute a state change once all other actions are

            if (chn->isClient()) {
                SetStateActionTemplate ssat(CStringHolder("SELF"), Value{"ACTIVE"});
                SetStateAction *ssa = (SetStateAction *)ssat.factory(chn);
                chn->enqueueAction(ssa);
            }
            else {
                // Only advance UPLOADING→DOWNLOADING. A late-finishing sync after
                // retries must not pull an ACTIVE channel back into DOWNLOADING.
                if (chn->getCurrent() == ChannelImplementation::UPLOADING) {
                    SetStateActionTemplate ssat(CStringHolder("SELF"), Value{"DOWNLOADING"});
                    chn->enqueueAction(ssat.factory(chn));
                }
            }
            return status;
        }
    }
    return status;
}

Action::Status SyncRemoteStatesAction::run() { return execute(); }

Action::Status SyncRemoteStatesAction::checkComplete() {
    usleep(5);
    if (status == New || status == NeedsRetry) {
        status = execute();
    }
    if (status == Suspended) {
        resume();
    }
    if (status != Running) {
        return status;
    }
    else {
        status = execute();
    }
    return status;
}

std::ostream &SyncRemoteStatesAction::operator<<(std::ostream &out) const {
    return out << "SyncRemoteStatesAction";
}
