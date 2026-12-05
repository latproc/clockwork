#include "Channel.h"
#include "ClientInterface.h"
#include "ConnectionManager.h"
#include "DebugExtra.h"
#include "IODCommand.h"
#include "Logger.h"
#include "MachineInterface.h"
#include "MachineShadowInstance.h"
#include "MessageEncoding.h"
#include "MessageLog.h"
#include "MessagingInterface.h"
#include "ProcessingThread.h"
#include "regular_expressions.h"
#include "SocketMonitor.h"
#include "SyncRemoteStatesAction.h"
#include "WaitAction.h"
#include "value.h"
#include <boost/thread.hpp>
#include <iostream>
#include <map>
#include <set>
#include <stdlib.h>
#include <string.h>


// Publisher PROPERTY/STATE must not block Clockwork. safeSend() spins on
// EAGAIN; a slow Humid fills the PAIR/PUB HWM and processing stalls for
// hundreds of ms. One DONTWAIT attempt; caller drops (next change resends).
static bool trySendChannel(zmq::socket_t &sock, const char *buf, size_t buflen,
                           const MessageHeader &header) {
    try {
        if (header.dest || header.source) {
            zmq::message_t hdr(sizeof(MessageHeader));
            memcpy(hdr.data(), &header, sizeof(MessageHeader));
            if (!sock.send(hdr, ZMQ_SNDMORE | ZMQ_DONTWAIT)) {
                return false;
            }
        }
        zmq::message_t msg(buflen);
        memcpy(msg.data(), buf, buflen);
        return sock.send(msg, ZMQ_DONTWAIT);
    }
    catch (const zmq::error_t &) {
        return false;
    }
}

// Humid/sampler publishers may drop a VALUE if the socket is full.
// CW2CW client channels must deliver STATE/PROPERTY or shadows wait forever.
static void sendChannelOut(bool publisher, zmq::socket_t &sock, const char *buf, size_t buflen,
                           const MessageHeader &header) {
    if (publisher) {
        trySendChannel(sock, buf, buflen, header);
        return;
    }
    safeSend(sock, buf, buflen, header);
}

std::map<std::string, Channel *> *Channel::all = 0;
std::map<std::string, ChannelDefinition *> *ChannelDefinition::all = 0;

boost::mutex Channel::update_mutex; // contols calls to addConnection and dropConnection
boost::mutex Channel::command_socket_mutex;
boost::mutex CommandSocketInfo::mutex;

State ChannelImplementation::CONNECTING("CONNECTING");
State ChannelImplementation::DISCONNECTED("DISCONNECTED");
State ChannelImplementation::DOWNLOADING("DOWNLOADING");
State ChannelImplementation::WAITSTART("WAITSTART");
State ChannelImplementation::UPLOADING("UPLOADING");
State ChannelImplementation::CONNECTED("CONNECTED");
State ChannelImplementation::ACTIVE("ACTIVE");

class chn_scoped_lock {
  public:
    chn_scoped_lock(const char *loc, boost::mutex &mut)
        : location(loc), mutex(mut), lock(mutex, boost::defer_lock) {
        lock.lock();
    }
    ~chn_scoped_lock() { lock.unlock(); }
    std::string location;
    boost::mutex &mutex;
    boost::unique_lock<boost::mutex> lock;
};

class CommandLogFilter : public MessageFilter {
  public:
    CommandLogFilter(Channel *chn, const char *hdr) : channel(chn), header(hdr) {}
    void init(MessageFilterInternals *init_data) override {}
    bool filter(char **buf, size_t &len) override;
    bool filter(char **buf, size_t &len, MessageHeader &mh) override;
    Channel *channel;
    std::string header;
};

bool CommandLogFilter::filter(char **buf, size_t &len, MessageHeader &mh) {
    return true;
}

bool CommandLogFilter::filter(char **buf, size_t &len) {
    return true;
}

class RemoteClockworkCommandFilterInternals : public MessageFilterInternals {};

class RemoteClockworkCommandFilter : public MessageFilter {
  public:
    RemoteClockworkCommandFilter(Channel *chn) : channel(chn) {}
    void init(MessageFilterInternals *init_data) override {}
    bool filter(char **buf, size_t &len) override;
    bool filter(char **buf, size_t &len, MessageHeader &mh) override;
    Channel *channel;
};

bool RemoteClockworkCommandFilter::filter(char **buf, size_t &len, MessageHeader &mh) {
    return filter(buf, len);
}

bool RemoteClockworkCommandFilter::filter(char **buf, size_t &len) {
    char *data = *buf;
    {
        FileLogger fl(program_name);
        fl.f() << "Channel " << channel->getName() << " subscriber received: " << data
               << " len:" << len << "\n";
    }
    if (len == 0) {
        return true;
    }
    IODCommand *command = parseCommandString(data);
    if (command) {
        if (command->param(0) == Value{"STATE"}) {
            MachineInstance *m = MachineInstance::find(command->param(1).asString().c_str());
            if (!m->isShadow()) {
                if (command->numParams() == 4 && command->param(3) == Value{channel->getAuthority()}) {
                    // do nothing, this is an echo of a command we sent
                    {
                        FileLogger fl(program_name);
                        fl.f() << "skipping echoed command\n";
                    }
                    delete command;
                    delete[] data;  // Free the original buffer
                    *buf = nullptr;
                    return false;
                }
                else {
                        std::string msg =
                        MessageEncoding::encodeState(m->getName(), command->param(2).sValue.c_str(),
                                                     (int64_t)channel->getAuthority());
                    delete[] data;  // Free the original buffer
                    len = msg.size() + 1;
                    *buf = new char[len];
                    memcpy(*buf, msg.c_str(), len);
                }
            }
        }
        delete command;
    }
    // If we reach here and haven't replaced the buffer, free the original
    if (*buf == data) {
        delete[] data;
        *buf = nullptr;
    }
    return true;
}

namespace {

    std::string get_thread_name() {
        std::string res;
        char tnam[100];
        int pgn_rc = pthread_getname_np(pthread_self(), tnam, 100);
        assert(pgn_rc == 0);
        res = tnam;
        return res;
    }

} // namespace

class ChannelInternals {
  public:
    ChannelInternals() : owning_thread_name(get_thread_name()), command_sock(0), cmd_sock_info(0), last_state("undefined") { }
    ~ChannelInternals() {
        if (command_sock) {
            int linger = 0;
            // Ensure ZeroMQ sockets are torn down without blocking
            command_sock->setsockopt(ZMQ_LINGER, &linger, sizeof(linger));
            delete command_sock;
            command_sock = 0;
        }
        if (cmd_sock_info) {
            delete cmd_sock_info;
            cmd_sock_info = 0;
        }
    }
    std::string getCommandSocketName(bool client_endpoint);

    std::string owning_thread_name;
    // used for the cmd_client/cmd_server interface to the main thread
    std::string command_sock_name;
    zmq::socket_t *command_sock;
    // used for sending commands to the main thread
    CommandSocketInfo *cmd_sock_info;
    MessageRouter router;
    boost::thread *monitor_thread = nullptr;
    boost::thread *subscriber_thread = nullptr;
    Value last_state;

};

MachineRecord::MachineRecord(MachineInstance *m) : machine(m), last_sent(0) {}

ChannelImplementation::ChannelImplementation()
    : monitors_exports(false), last_modified(0), last_checked(0), authority(0) {
    authority = random();
}

ChannelImplementation::~ChannelImplementation() = default;

Channel::Channel(const std::string &ch_name, const std::string &type)
    : MachineInstance(ch_name.c_str(), type.c_str()), ChannelImplementation(),
      channel_name(ch_name), internals(0), port(0), mif(0), communications_manager(0),
      monit_subs(0), monit_pubs(0), connect_responder(0), disconnect_responder(0), throttle_time(0),
      connections(0), aborted(false), started_(false), cmd_client(0), cmd_server(0),
      last_throttled_send(0), does_monitor(false), does_share(false), does_update(false),
      last_client_status_send_us_(0), pending_client_status_(false),
      active_status_first_us_(0), active_status_last_us_(0), last_shadow_reconcile_us_(0),
      last_shadow_assert_us_(0), shadow_untaught_reported_(false) {
    internals = new ChannelInternals();
    if (all == nullptr) {
        all = new std::map<std::string, Channel *>;
    }
    (*all)[channel_name] = this;
    if (::machines.find(ch_name) == ::machines.end()) {
        ::machines[ch_name] = this;
    }

    // make sure the channel is in the LIST of channels
    if (::machines.find("CHANNELS") != ::machines.end()) {
        MachineInstance *channel_list = ::machines["CHANNELS"];
        size_t i, n = channel_list->parameters.size();
        for (i = 0; i < n; i++) {
            if (channel_list->parameters.at(i).val == Value{ch_name}) {
                break;
            }
        }
        if (i <= n) {
            Value v_nam(channel_name.c_str());
            channel_list->addParameter(v_nam);
        }
    }
}

Channel::~Channel() {
    stop();
    std::set<MachineInstance *>::iterator iter = this->channel_machines.begin();
    while (iter != channel_machines.end()) {
        MachineInstance *machine = *iter++;
        machine->unpublish();
    }
    remove(channel_name);
    prepare_to_remove(this);
    delete communications_manager;
    delete internals;
}

void Channel::addSocket(int route_id, const char *addr) {
    internals->router.addRoute(route_id, ZMQ_PAIR, addr);
}

void Channel::syncInterfaceProperties(MachineInstance *m, std::list<std::string> &messages) {
    if (!definition()->hasFeature(ChannelDefinition::ReportPropertyChanges)) {
        DBG_CHANNELS << "ReportPropertyChanges not set for " << channel_name << " not syncing properties\n";
        return;
    }
    if (m->isShadow()) {
        DBG_CHANNELS << "skipping shadow machine " << m->getName() << " not syncing properties\n";
        return;
    }
    if (definition()->updates_names.count(m->getName()) ||
        definition()->shares_names.count(m->getName())) {

        auto found = definition()->updates_names.find(m->getName());
        if (found == definition()->updates_names.end()) {
            found = definition()->shares_names.find(m->getName());
            if (found == definition()->shares_names.end()) {
                return;
            }
        }
        const std::pair<std::string, Value> elem = *found;
        std::string interface_name(elem.second.asString());

        MachineClass *mc = MachineClass::find(interface_name.c_str());
        if (!mc) {
            std::string msg = MessageLog::instance()->add("Warning: Interface ", interface_name,
                                                          " is not defined");
            DBG_CHANNELS << msg << "\n";
            return;
        }
        MachineInterface *mi = dynamic_cast<MachineInterface *>(mc);
        if (mi) {
            DBG_CHANNELS << "collecting properties for machine " << m->getName() << ":" << mi->name
                         << "\n";
            std::set<std::string>::iterator props = mi->property_names.begin();
            while (props != mi->property_names.end()) {
                const std::string &s = *props++;
                Value v = m->getValue(s);
                if (v != SymbolTable::Null) {
                        std::string cmd = MessageEncoding::encodeCommand("PROPERTY", Value{m->getName()}, Value{s}, v,
                                                               Value{definition()->getAuthority()});
                    messages.push_back(cmd);
                }
                else {
                    DBG_CHANNELS << "Note: machine " << m->getName() << " does not have a property "
                                 << s << " corresponding to interface " << interface_name << "\n";
                }
            }
        }
        else {
            DBG_CHANNELS << "could not find the interface definition for " << m->getName() << "\n";
        }
    }
}

bool Channel::syncRemoteStates(std::list<std::string> &messages) {
    DBG_CHANNELS << "Channel " << channel_name << " syncRemoteStates " << current_state << "\n";
    // publishers do not initially send the state of all machines
    if (definition()->isPublisher()) {
        return false;
    }
    if (current_state == ChannelImplementation::DISCONNECTED) {
        return false;
    }

    if (isClient()) {
        if (definition()->hasFeature(ChannelDefinition::ReportStateChanges)) {
            std::set<MachineInstance *>::iterator iter = this->channel_machines.begin();
            while (iter != channel_machines.end()) {
                MachineInstance *m = *iter++;
                if (!m->isShadow()) {
                    std::string state(m->getCurrentStateString());
                    DBG_CHANNELS << "Machine " << m->getName() << " current state: " << state
                                 << "\n";
                    std::string msg = MessageEncoding::encodeState(m->getName(), state, authority);
                    messages.push_back(msg);
                }
            }
        }
        if (definition()->hasFeature(ChannelDefinition::ReportPropertyChanges)) {
            std::set<MachineInstance *>::iterator iter = this->channel_machines.begin();
            while (iter != channel_machines.end()) {
                MachineInstance *m = *iter++;
                // look at the interface defined for this machine and for each property
                // on the interface, send the current value
                syncInterfaceProperties(m, messages);
            }
        }
    }
    else {
        if (definition()->hasFeature(ChannelDefinition::ReportStateChanges)) {
            std::set<MachineInstance *>::iterator iter = this->channel_machines.begin();
            while (iter != channel_machines.end()) {
                MachineInstance *m = *iter++;
                if (!m->isShadow()) {
                    const char *state = m->getCurrentStateString();
                    char buf[200];
                    if (cmd_client) {
                        auto msg = MessageEncoding::encodeState(m->getName(), state,
                                                                 definition()->authority);
                        messages.push_back(msg);
                        //std::string response;
                        //sendMessage(msg, *cmd_client, response, mh);
                        //safeSend(*cmd_client, msg, strlen(msg));
                    }
                    else {
                        sendStateChange(m, state, definition()->authority);
                    }
                }
            }
        }
        if (definition()->hasFeature(ChannelDefinition::ReportPropertyChanges)) {
            std::set<MachineInstance *>::iterator iter = this->channel_machines.begin();
            while (iter != channel_machines.end()) {
                MachineInstance *m = *iter++;
                // look at the interface defined for this machine and for each property
                // on the interface, send the current value
                syncInterfaceProperties(m, messages);
            }
        }
        /*
                if (cmd_client) {
                    std::string ack;
                    sendMessage("done", *cmd_client, ack);
                }
                else {
                    assert(false);
                    mif->send("done");
                }
        */
    }
    DBG_CHANNELS << "Channel " << channel_name << " syncRemoteStatesDone\n";
    return true;
}

void Channel::sendClientHandshakeStatus(const char *reason) {
    if (!isClient() || !cmd_client) {
        return;
    }
    MessageHeader mh(MessageHeader::SOCK_CTRL, MessageHeader::SOCK_CTRL, false);
    mh.start_time = microsecs();
    char buf[160];
    snprintf(buf, sizeof(buf), "Channel %s (client); sending 'status' to partner (%s)",
             channel_name.c_str(), reason ? reason : "handshake");
    MessageLog::instance()->add(buf);
    DBG_CHANNELS << buf << "\n";
    safeSend(*cmd_client, "status", 6, mh);
    last_client_status_send_us_ = mh.start_time;
}

void Channel::maybeRetryClientHandshakeStatus() {
    if (!isClient() || current_state != ChannelImplementation::DOWNLOADING) {
        return;
    }
    if (!cmd_client || connections == 0) {
        return;
    }
    if (communications_manager && communications_manager->monit_subs.disconnected()) {
        return;
    }
    const uint64_t now = microsecs();
    if (last_client_status_send_us_ != 0 &&
        (now - last_client_status_send_us_) < client_status_retry_us_) {
        return;
    }
    sendClientHandshakeStatus(last_client_status_send_us_ == 0 ? "enter" : "retry");
}

bool Channel::shouldIgnoreWaitStart(const State &prior) const {
    // Do not regress a handshake that already left WAITSTART.
    return prior == ChannelImplementation::UPLOADING ||
           prior == ChannelImplementation::DOWNLOADING ||
           prior == ChannelImplementation::ACTIVE;
}

Action::Status Channel::setState(const State &new_state, uint64_t authority, bool resume) {
    const State prior = current_state;

    // Server: refuse WAITSTART if handshake already progressed (queued action race).
    if (!isClient() && new_state == ChannelImplementation::WAITSTART &&
        shouldIgnoreWaitStart(prior)) {
        char buf[160];
        snprintf(buf, sizeof(buf),
                 "Channel %s: ignoring WAITSTART while already in %s", channel_name.c_str(),
                 prior.getName().c_str());
        MessageLog::instance()->add(buf);
        DBG_CHANNELS << buf << "\n";
        return Action::Complete;
    }

    MachineInstance::setState(new_state, authority, resume);
    setNeedsCheck(); // conservative: likely to need attention after a setstate
    DBG_CHANNELS << "--- Channel " << channel_name << " " << getCurrent() << " --> " << new_state << " authority "
                 << authority << " resume " << resume << "\n";
    if (new_state != ChannelImplementation::DISCONNECTED && connections == 0) {
        // can only change state if the channel is actually connected
        if (!communications_manager || (isClient() && !communications_manager->monit_setup)) {
            {
                FileLogger fl(program_name);
                fl.f() << channel_name << " state change to " << new_state
                       << " failed. Subscription manager is not initialised\n";
                DBG_CHANNELS << channel_name << " state change to " << new_state
                       << " failed. Subscription manager is not initialised\n";
            }
            return Action::Failed;
        }
        if ((isClient() && communications_manager->monit_setup->disconnected()) ||
            communications_manager->monit_subs.disconnected()) {
            {
                FileLogger fl(program_name);
                fl.f() << channel_name << " state change to " << new_state
                       << " failed. command socket is not connected\n";
                DBG_CHANNELS << channel_name << " state change to " << new_state
                       << " failed. command socket is not connected\n";
            }
            return Action::Failed;
        }
        if (communications_manager->monit_subs.disconnected()) {
            {
                FileLogger fl(program_name);
                fl.f() << channel_name << " state change to " << new_state
                       << " failed. Subscriber is disconnected\n";
                DBG_CHANNELS << channel_name << " state change to " << new_state
                       << " failed. Subscriber is disconnected\n";
            }
            return Action::Failed;
        }
    }

    Action::Status res = MachineInstance::setState(new_state, 0, resume);
    char buf[100];
    if (res != Action::Complete) {
        DBG_CHANNELS << "Action " << *this << " not complete\n";
        snprintf(buf, 100, "Channel %s SetState to %s not complete", channel_name.c_str(), new_state.getName().c_str() );
        MessageLog::instance()->add(buf);
        DBG_CHANNELS << buf << "\n";
        return res;
    }
    // Sustained-status latch is only meaningful while ACTIVE. Leaving ACTIVE
    // (including UPLOADING) drops it so one late status cannot restart sync.
    if (new_state != ChannelImplementation::ACTIVE) {
        active_status_first_us_ = 0;
        active_status_last_us_ = 0;
    }
    // Shadows stay at their defaults until ACTIVE. UPLOADING and DOWNLOADING
    // only stage the remote picture. Owners are not reset.
    if (prior == ChannelImplementation::ACTIVE && new_state != ChannelImplementation::ACTIVE) {
        revertShadowsToDefaults();
    }
    if (new_state == ChannelImplementation::CONNECTED) {
        snprintf(buf, 100, "Channel %s CONNECTED", channel_name.c_str());
        MessageLog::instance()->add(buf);
        DBG_CHANNELS << buf << "\n";
        enableShadows();
        setNeedsCheck();
        if (isClient()) {
            snprintf(buf, 100, "Channel %s (client); setting state to DOWNLOADING",
                     channel_name.c_str());
            MessageLog::instance()->add(buf);
            DBG_CHANNELS << buf << "\n";
            SetStateActionTemplate ssat(CStringHolder("SELF"), Value{"DOWNLOADING"});
            enqueueAction(
                ssat.factory(this)); // execute this state change once all other actions are done
        }
    }
    else if (new_state == ChannelImplementation::WAITSTART) {
        assert("Client channel should not WAITSTART" && !isClient());
        snprintf(buf, 100, "Channel %s: (%s) setting state to WAITSTART", channel_name.c_str(),
                 (isClient()) ? "client" : "server");
        MessageLog::instance()->add(buf);
        DBG_CHANNELS << buf << "\n";
        enableShadows();
        // Consume latched early "status" so we do not depend on a client resend.
        if (pending_client_status_) {
            pending_client_status_ = false;
            snprintf(buf, 100,
                     "Channel %s: applying latched client 'status' after WAITSTART",
                     channel_name.c_str());
            MessageLog::instance()->add(buf);
            DBG_CHANNELS << buf << "\n";
            SetStateActionTemplate ssat(CStringHolder("SELF"), Value{"UPLOADING"});
            enqueueAction(ssat.factory(this));
        }
    }
    else if (new_state == ChannelImplementation::UPLOADING) {
        snprintf(buf, 100, "Channel %s: (%s) setting state to UPLOADING", channel_name.c_str(),
                 (isClient()) ? "client" : "server");
        MessageLog::instance()->add(buf);
        DBG_CHANNELS << buf << "\n";

        // Handshake has progressed; clear any leftover latch/retry clock.
        pending_client_status_ = false;
        if (isClient()) {
            last_client_status_send_us_ = 0;
        }

        setNeedsCheck();
        SyncRemoteStatesActionTemplate srsat(this, cmd_client);
        enqueueAction(srsat.factory(this));
    }
    else if (new_state == ChannelImplementation::DOWNLOADING) {
        snprintf(buf, 100, "Channel %s: (%s) setting state to DOWNLOADING", channel_name.c_str(),
                 (isClient()) ? "client" : "server");
        MessageLog::instance()->add(buf);
        DBG_CHANNELS << channel_name << " DOWNLOADING\n";
        if (isClient()) {
            sendClientHandshakeStatus("enter DOWNLOADING");
        }
        else {
            MessageHeader mh(MessageHeader::SOCK_CTRL, MessageHeader::SOCK_CTRL, false);
            mh.start_time = microsecs();
            snprintf(buf, 100, "Channel %s is server; sending 'done' to partner",
                     channel_name.c_str());
            MessageLog::instance()->add(buf);
            DBG_CHANNELS << buf << "\n";

            mh.needReply(true);
            safeSend(*cmd_client, "done", 4, mh);
        }
    }
    else if (new_state == ChannelImplementation::DISCONNECTED) {
        snprintf(buf, 100, "Channel %s DISCONNECTED", channel_name.c_str());
        MessageLog::instance()->add(buf);
        DBG_CHANNELS << channel_name << " DISCONNECTED\n";
        disableShadows();
        setNeedsCheck();
        last_client_status_send_us_ = 0;
        pending_client_status_ = false;
    }
    else if (new_state == ChannelImplementation::ACTIVE) {
        last_client_status_send_us_ = 0;
        pending_client_status_ = false;
        // DISCONNECTED disables shadows; WAITSTART/CONNECTED may not run
        // again before ACTIVE (overlapping dual iod start).
        enableShadows();
        applyStagedShadows();
        setNeedsCheck();
        // Check liveness on the next housekeeping pass rather than waiting out
        // the reconcile interval.
        last_shadow_reconcile_us_ = 0;
        // And re-assert our own picture straight away: a mirror that missed this
        // handshake's picture is corrected now, not one period later.
        last_shadow_assert_us_ = 0;
        shadow_untaught_reported_ = false;
    }
    return res;
}

Action::Status Channel::setState(const char *new_state_cstr, uint64_t authority, bool resume) {
    State new_state(new_state_cstr);
    return setState(new_state, authority, resume);
}

void Channel::start() {
    std::string start_thread_name = get_thread_name();
    DBG_CHANNELS << "Channel " << channel_name << " starting from thread " << start_thread_name << "\n";
    if (start_thread_name != internals->owning_thread_name) {
        NB_MSG << "Channel " << channel_name << " starting from thread " << start_thread_name
                     << " owned by " << internals->owning_thread_name << "\n";
        // TODO: assert(false);
    }

    if (!definition_) {
        // Recover definition by type if create path did not bind it yet.
        definition_ = ChannelDefinition::find(_type.c_str());
    }
    if (!definition_) {
        char buf[160];
        snprintf(buf, sizeof(buf),
                 "Error: Channel %s start() with null definition (type %s)",
                 channel_name.c_str(), _type.c_str());
        MessageLog::instance()->add(buf);
        NB_MSG << buf << "\n";
        return;
    }

    if (isClient()) {
        startSubscriber();
    }
    else {
        if (definition()->isPublisher()) {
            startServer(eZMQ);
        }
        else {
            startSubscriber();
        }
    }
    started_ = true;
}

void Channel::stop() {
    std::string stop_thread_name = get_thread_name();
    if (stop_thread_name != internals->owning_thread_name) {
        NB_MSG << "Channel " << channel_name << " stopping from thread " << stop_thread_name
                     << " owned by " << internals->owning_thread_name << "\n";
        // TODO: assert(false);
    }
    //TBD fix machines that publish to this channel
    disableShadows();
    if (isClient()) {
        if (definition()->monitors() || monitors()) {
            stopSubscriber();
        }
    }
    else {
        if (definition()->updates() || updates() || definition()->shares_machines() ||
            shares_machines()) {
            stopSubscriber();
        }
    }
    started_ = false;
}

void Channel::startChannels() {
    if (!all || all->size() == 0) {
        DBG_CHANNELS << "No channels to start\n";
        return;
    }
    std::map<std::string, Channel *>::iterator iter = all->begin();
    while (iter != all->end()) {
        Channel *chn = (*iter).second;
        iter++;
        if (!chn->started()) {
            DBG_CHANNELS << "starting " << chn->getName() << "\n";
            chn->start();
        }
        else {
            DBG_CHANNELS << chn->getName() << " is already started\n";
        }
    }
}

//NOTE: currently this method is not used
void Channel::stopChannels() {
    std::map<std::string, Channel *>::iterator iter = all->begin();
    while (iter != all->end()) {
        Channel *chn = (*iter).second;
        iter++;
        if (!chn->started()) {
            chn->stop();
        }
    }
}

bool Channel::started() { return started_; }

void Channel::addConnection() {
    boost::mutex::scoped_lock lock(update_mutex);
    ++connections;
    char buf[100];
    snprintf(buf, 100, "Channel %s [%s] added connection %d", channel_name.c_str(),
             current_state.getName().c_str(), connections);
    MessageLog::instance()->add(buf);
    DBG_CHANNELS << buf << "\n";

    if (connections == 1) {
        if (isClient()) {
            if (definition()->isPublisher()) {
                SetStateActionTemplate ssat(CStringHolder("SELF"), Value{"ACTIVE"});
                enqueueAction(ssat.factory(
                    this)); // execute this state change once all other actions are complete
            }
            else {
                WaitActionTemplate *wat = new WaitActionTemplate(50);
                SetStateActionTemplate *ssat_connected =
                    new SetStateActionTemplate(CStringHolder("SELF"), Value{"CONNECTED"});
                MachineCommandTemplate mc("download_channel_state", "");
                mc.setActionTemplate(wat);
                mc.setActionTemplate(ssat_connected);
                enqueueAction(mc.factory(
                    this)); // execute this state change once all other actions are complete
                //SetStateActionTemplate ssat(CStringHolder("SELF"), "DOWNLOADING" );
                //enqueueAction(ssat.factory(this)); // execute this state change once all other actions are complete
            }
        }
        else {
            if (definition()->isPublisher()) {
                SetStateActionTemplate ssat(CStringHolder("SELF"), Value{"ACTIVE"});
                enqueueAction(ssat.factory(this));
            }
            else if (shouldIgnoreWaitStart(current_state)) {
                // Handshake already progressed (e.g. early status applied); do not regress.
                std::stringstream ss;
                ss << "Channel " << channel_name
                   << " first connection while already in " << current_state
                   << "; skipping WAITSTART";
                MessageLog::instance()->add(ss.str());
                DBG_CHANNELS << ss.str() << "\n";
            }
            else {
                SetStateActionTemplate ssat(CStringHolder("SELF"), Value{"WAITSTART"});
                enqueueAction(ssat.factory(this));
            }
        }
    }
    else if (isClient()) {
        assert("Cannot add a second connection to a client" && false);
    }
    else if (!definition()->isPublisher()) {
        if (current_state != ChannelImplementation::WAITSTART &&
            !shouldIgnoreWaitStart(current_state)) {
            std::stringstream ss;
            ss << "Channel " << channel_name << " added another connection " << connections
               << " when in state: " << current_state << "; now waiting for start";
            MessageLog::instance()->add(ss.str());
            DBG_CHANNELS << buf << "\n";
            SetStateActionTemplate ssat(CStringHolder("SELF"), Value{"WAITSTART"});
            enqueueAction(ssat.factory( this));
        }
    }
}

void Channel::dropConnection() {
    boost::mutex::scoped_lock lock(update_mutex);
    //assert(connections);
    if (!connections) { return; }

    char buf[100];
    snprintf(buf, 100, "Channel %s [%s] lost connection %d", channel_name.c_str(),
             current_state.getName().c_str(), connections);
    MessageLog::instance()->add(buf);
    DBG_CHANNELS << buf << "\n";

    --connections;

    if (!connections) {
        SetStateActionTemplate ssat(CStringHolder("SELF"), Value{"DISCONNECTED"});
        enqueueAction(
            ssat.factory(this)); // execute this state change once all other actions are complete
    }
    assert(connections >= 0);
    if (connections == 0) {
        //DBG_CHANNELS << "last connection dropped, stopping channel " << channel_name << "\n";
        //stopServer();
        //delete this;
    }
}

Channel &Channel::operator=(const Channel &other) {
    assert(false);
    return *this;
}

std::ostream &Channel::operator<<(std::ostream &out) const {
    out << "CHANNEL";
    return out;
}

std::ostream &operator<<(std::ostream &out, const Channel &m) { return m.operator<<(out); }

bool Channel::operator==(const Channel &other) { return false; }

void Channel::setPort(unsigned int new_port) {
    assert(port == 0);
    port = new_port;
}

unsigned int Channel::getPort() const {
    if (port == 0) {
        const Value &port_v = properties.find("port");
        int64_t port_num;
        if (port_v.asInteger(port_num)) {
            return static_cast<unsigned int>(port_num);
        }
    }
    return port;
}

int Channel::uniquePort(unsigned int start, unsigned int end) {
    int res = 0;
    char address_buf[40];
    while (true) {
        try {
            zmq::socket_t test_bind(*MessagingInterface::getContext(), ZMQ_PULL);
            res = static_cast<int>(random() % (end - start + 1) + start);
            snprintf(address_buf, 40, "tcp://*:%d", res);
            test_bind.bind(address_buf);
            int linger = 0; // do not wait at socket close time
            test_bind.setsockopt(ZMQ_LINGER, &linger, sizeof(linger));
            break;
        }
        catch (const zmq::error_t &err) {
            if (zmq_errno() != EADDRINUSE) {
                break;
            }
        }
    }
    return res;
}

ChannelDefinition::ChannelDefinition(const char *n, ChannelDefinition *prnt)
    : MachineClass(n), parent(prnt), ignore_response(false) {
    if (!all) {
        all = new std::map<std::string, ChannelDefinition *>;
    }
    (*all)[n] = this;
    addState("DISCONNECTED");
    addState("CONNECTED");
    addState("CONNECTING");
    addState("WAITSTART");
    addState("UPLOADING");
    addState("DOWNLOADING");
    addState("ACTIVE");
    default_state = State("DISCONNECTED");
    initial_state = State("DISCONNECTED");
    features.insert(ReportPropertyChanges);
    features.insert(ReportStateChanges);
    disableAutomaticStateChanges();
}

void ChannelDefinition::addFeature(Feature f) { features.insert(f); }

void ChannelDefinition::removeFeature(Feature f) { features.erase(f); }

bool ChannelDefinition::hasFeature(Feature f) const { return features.count(f) != 0; }

/* find the interface definition for a machine updated by this channel */
MachineClass *ChannelDefinition::interfaceFor(const char *monitored_machine) const {
    std::map<std::string, Value>::const_iterator found = updates_names.find(monitored_machine);
    if (found != updates_names.end()) {
        return MachineClass::find((*found).second.asString().c_str());
    };
    found = shares_names.find(monitored_machine);
    if (found != shares_names.end()) {
        return MachineClass::find((*found).second.asString().c_str());
    };
    return 0;
}

ChannelDefinition *ChannelDefinition::find(const char *channel_name) {
    if (!all) {
        return 0;
    }
    std::map<std::string, ChannelDefinition *>::iterator found = all->find(channel_name);
    if (found == all->end()) {
        return 0;
    }
    return (*found).second;
}
Channel *ChannelDefinition::instantiate(unsigned int port) {

    Channel *chn = Channel::findByType(name);
    if (!chn) {
        chn = Channel::create(port, this);
    }
    if (chn) {
        Channel::setupCommandSockets();
    }
    return chn;
}

Value ChannelDefinition::getValue(const char *property) const {
    std::map<std::string, Value>::const_iterator iter = options.find(property);
    if (iter == options.end()) {
        return SymbolTable::Null;
    }
    return (*iter).second;
}

bool ChannelDefinition::isPublisher() const { return ignore_response; }
void ChannelDefinition::setPublisher(bool which) { ignore_response = which; }

bool ChannelImplementation::monitors() const {
    return monitors_exports || !monitors_names.empty() || !monitors_patterns.empty() ||
           !monitors_properties.empty();
}

bool ChannelImplementation::updates() const { return !updates_names.empty(); }

bool ChannelImplementation::shares_machines() const { return !shares_names.empty(); }

class ChannelConnectMonitor : public EventResponder {
  public:
    ChannelConnectMonitor(Channel *channel) : chn(channel) {}
    void operator()(const zmq_event_t &event_, const char *addr_) { chn->addConnection(); }
    Channel *chn;
};
class ChannelDisconnectMonitor : public EventResponder {
  public:
    ChannelDisconnectMonitor(Channel *channel) : chn(channel) {}
    void operator()(const zmq_event_t &event_, const char *addr_) { chn->dropConnection(); }
    Channel *chn;
};

void Channel::startServer(ProtocolType proto) {
    //DBG_CHANNELS << channel_name << " startServer\n";
    if (mif) {
        DBG_CHANNELS << "Channel::startServer() called when mif is already allocated\n";
        return;
    }
    if (internals->monitor_thread) {
        DBG_CHANNELS << "Channel " << channel_name << " already prepared as a server\n";
        return;
    }

    mif = MessagingInterface::create("*", port, proto);
    monit_subs = new SocketMonitor(*mif->getSocket());

    connect_responder = new ChannelConnectMonitor(this);
    disconnect_responder = new ChannelDisconnectMonitor(this);
    monit_subs->addResponder(ZMQ_EVENT_ACCEPTED, connect_responder);
    monit_subs->addResponder(ZMQ_EVENT_DISCONNECTED, disconnect_responder);
    internals->monitor_thread = new boost::thread(boost::ref(*monit_subs));
    mif->start();
}

void Channel::abort_all() {
    if (!all) { return; }
    for (auto iter = all->begin(); iter != all->end(); ) {
        iter->second->abort();
        iter = all->erase(iter);
    }
}

void Channel::startClient() {
    DBG_CHANNELS << channel_name << " startClient\n";
    if (mif) {
        DBG_CHANNELS << "Channel::startClient() called when mif is already allocated\n";
        return;
    }

    Value host = getValue("host");
    if (host == SymbolTable::Null) {
        host = "localhost";
    }
    Value port_val = getValue("port");
    if (port_val == SymbolTable::Null) {
        port = 5555;
    }
    else {
        int64_t remote_port;
        if (port_val.asInteger(remote_port)) {
            port = (int)remote_port;
        }
        else {
            port = 5555;
        }
    }

    mif = MessagingInterface::create(host.asString().c_str(), port, eCHANNEL);
    monit_subs = new SocketMonitor(*mif->getSocket());

    connect_responder = new ChannelConnectMonitor(this);
    disconnect_responder = new ChannelDisconnectMonitor(this);
    //cmd_socket = &subscription_manager.setup;
    monit_subs->addResponder(ZMQ_EVENT_ACCEPTED, connect_responder);
    monit_subs->addResponder(ZMQ_EVENT_DISCONNECTED, disconnect_responder);
    internals->monitor_thread = new boost::thread(boost::ref(*monit_subs));
    mif->start();
}

// intended to be called when a connection is dropped before the
// connection is deleted but we no longer delete connections
//
void Channel::stopServer() {
    return;

    if (internals->monitor_thread) {
        monit_subs->abort();
        delete internals->monitor_thread;
        internals->monitor_thread = nullptr;
    }
    if (monit_subs) {
        if (connect_responder) {
            monit_subs->removeResponder(ZMQ_EVENT_ACCEPTED, connect_responder);
            delete connect_responder;
            connect_responder = 0;
        }
        if (disconnect_responder) {
            monit_subs->removeResponder(ZMQ_EVENT_DISCONNECTED, disconnect_responder);
            delete disconnect_responder;
            disconnect_responder = 0;
        }
        delete monit_subs;
        monit_subs = 0;
    }
}

// the client and server enter the downloading and uploading states
// in opposite orders.

// This is used within the channels thread to manage the initial exchange
// of data for the channel

void Channel::checkStateChange(std::string event) {
    char buf[160];
    DBG_CHANNELS << "Received " << event << " in " << current_state << " on " << channel_name
                 << "\n";

    //if (event == "ack" && current_state != ChannelImplementation::DOWNLOADING && current_state != ChannelImplementation::UPLOADING)
    //  return;

    if (current_state == ChannelImplementation::DISCONNECTED) {
        checkCommunications();
        if (current_state == ChannelImplementation::DISCONNECTED) {
            // Server: latch early "status" so WAITSTART can apply it when ready.
            if (!isClient() && event == "status") {
                pending_client_status_ = true;
                snprintf(buf, sizeof(buf),
                         "Channel %s latched early 'status' while DISCONNECTED",
                         channel_name.c_str());
                MessageLog::instance()->add(buf);
                DBG_CHANNELS << buf << "\n";
            }
            return;
        }
    }
    if (isClient()) {
        if (current_state == ChannelImplementation::DOWNLOADING) {
            snprintf(buf, 100, "Channel %s (client) setting state to UPLOADING in checkStateChange",
                     channel_name.c_str());
            MessageLog::instance()->add(buf);
            DBG_CHANNELS << buf << "\n";
            last_client_status_send_us_ = 0; // stop retries once partner advances us
            if (setState(ChannelImplementation::UPLOADING) == Action::Failed) {
            }
        }
        else if (current_state == ChannelImplementation::UPLOADING) {
            snprintf(buf, 100, "Channel %s (client) becomming ACTIVE in checkStateChange", channel_name.c_str());
            MessageLog::instance()->add(buf);
            DBG_CHANNELS << channel_name << " -> ACTIVE\n";
            setState(ChannelImplementation::ACTIVE);
        }
        else {
            DBG_CHANNELS << "Unexpected channel state " << current_state << " on " << channel_name
                         << "\n";
            //assert(false);
        }
    }
    else {
        // "status" may arrive before WAITSTART. Latch it and also rely on client retry.
        if (current_state == ChannelImplementation::CONNECTED && event == "status") {
            pending_client_status_ = false;
            setState(ChannelImplementation::UPLOADING);
        }
        else if (current_state == ChannelImplementation::WAITSTART && event == "status") {
            pending_client_status_ = false;
            setState(ChannelImplementation::UPLOADING);
        }
        else if (current_state == ChannelImplementation::ACTIVE && event == "status") {
            // Do not call setState here. A single late status must not restart
            // sync (that reopened the UPLOADING thrash). Sustained status is a
            // reconnect whose DISCONNECTED was missed; checkCommunications
            // turns that latch into one UPLOADING.
            const uint64_t now = microsecs();
            if (active_status_first_us_ == 0) {
                active_status_first_us_ = now;
                snprintf(buf, sizeof(buf),
                         "Channel %s: client status while ACTIVE, latching reconnect",
                         channel_name.c_str());
                MessageLog::instance()->add(buf);
                DBG_CHANNELS << buf << "\n";
                FileLogger fl(program_name);
                fl.f() << buf << "\n";
            }
            active_status_last_us_ = now;
        }
        else if (current_state == ChannelImplementation::UPLOADING) {
            if (event == "status") {
                // Already uploading; do not restart sync (retries would thrash).
                pending_client_status_ = false;
                snprintf(buf, sizeof(buf),
                         "Channel %s: ignoring duplicate 'status' while UPLOADING",
                         channel_name.c_str());
                MessageLog::instance()->add(buf);
            }
            else {
                setState(ChannelImplementation::ACTIVE);
            }
        }
        else if (current_state == ChannelImplementation::DOWNLOADING) {
            if (event == "status") {
                // Client still in handshake (or already ACTIVE and retrying late).
                // Re-send done and finish server side so we cannot stick in DOWNLOADING.
                if (cmd_client) {
                    MessageHeader mh(MessageHeader::SOCK_CTRL, MessageHeader::SOCK_CTRL, false);
                    mh.start_time = microsecs();
                    mh.needReply(true);
                    snprintf(buf, sizeof(buf),
                             "Channel %s is server; re-sending 'done' (client status while "
                             "DOWNLOADING)",
                             channel_name.c_str());
                    MessageLog::instance()->add(buf);
                    safeSend(*cmd_client, "done", 4, mh);
                }
                setState(ChannelImplementation::ACTIVE);
            }
            else {
                setState(ChannelImplementation::ACTIVE);
            }
        }
        else {
            if (event == "status") {
                pending_client_status_ = true;
                snprintf(buf, sizeof(buf),
                         "Channel %s latched early 'status' in state %s", channel_name.c_str(),
                         current_state.getName().c_str());
                MessageLog::instance()->add(buf);
                DBG_CHANNELS << buf << "\n";
            }
            else {
                DBG_CHANNELS << "Unexpected channel state " << current_state << " on "
                             << channel_name << "\n";
            }
            //assert(false);
        }
    }
}

bool Channel::isClient() { return (definition_file != "dynamic"); }

// used to stop the channel thread
void Channel::abort() {
    aborted = true;
    if (monit_subs) {

        monit_subs->abort();
    }
}

void Channel::operator()() {
    std::string thread_name(channel_name);
    thread_name += " subscriber";
#ifdef __APPLE__
    pthread_setname_np(thread_name.c_str());
#else
    pthread_setname_np(pthread_self(), thread_name.c_str());
#endif

    /*  Clients need to use a Subscription Manager to connect to the remote end
        and need to setup a host and port for that purpose.
        Servers need to monitor a subscriber socket
        Both cases use a cmd socket to communicate between the main thread and
        the Subscription Manager.
    */
    if (isClient()) {
        Value host = getValue("host");
        const Value &port_val = getValue("port");
        if (host == SymbolTable::Null) {
            if (definition_->options.find("host") != definition_->options.end()) {
                const Value item = definition_->options.at("host");
                host = item.sValue;
            }
            else {
                host = "localhost";
            }
        }

        int64_t port = 0;
        if (!port_val.asInteger(port)) {
            if (definition_->options.find("port") != definition_->options.end()) {
                const Value item = definition_->options.at("port");
                port = item.iValue;
            }
            if (port == 0) {
                return;
            }
        }

        DBG_CHANNELS << " channel " << channel_name << " starting subscription to " << host << ":"
                     << port << "\n";
        communications_manager = new SubscriptionManager(definition()->name.c_str(), eCHANNEL,
                                                         host.asString().c_str(), 0, (int)port);
    }
    else {
        communications_manager =
            new SubscriptionManager(definition()->name.c_str(), eCHANNEL, "*", port);
    }
#if 1
    {
        int retry = 1;
        // TBD why is it necessary to have this loop? may introduce more problems than it solves
        while (cmd_server == 0) {
            try {
                cmd_server = createCommandSocket(false);
                if (!cmd_server) {
                    DBG_CHANNELS << "failed to create internal channel command listener socket\n";
                    if (--retry == 0) {
                        assert(false);
                        exit(2);
                    }
                    usleep(10);
                }
            }
            catch (const zmq::error_t &err) {
                DBG_CHANNELS << "Channel " << channel_name << " ZMQ error: " << errno << ": "
                             << zmq_strerror(errno)
                             << " trying to create internal channel command listener socket\n";
                if (--retry == 0) {
                    assert(false);
                    exit(2);
                }
                usleep(10);
            }
        }
    }
#endif
    usleep(500);
    char start_cmd[20];
    DBG_CHANNELS << "channel " << channel_name
                 << " thread waiting for start message from command server\n";
    size_t start_len;
    safeRecv(*cmd_server, start_cmd, 20, true, start_len, 0);
    if (!start_len) {
        FileLogger fl(program_name);
        fl.f() << channel_name << " error getting start message\n";
    }
    safeSend(*cmd_server, "ok", 2);

    zmq::pollitem_t *items = 0;
    DBG_CHANNELS << "channel " << channel_name << " thread received start message\n";

    //SetStateActionTemplate ssat(CStringHolder("SELF"), "CONNECTED" );
    //enqueueAction(ssat.factory(this)); // execute this state change once all other actions are

    SubscriptionManager *sm = dynamic_cast<SubscriptionManager *>(communications_manager);
    int cmd_server_idx = 0;

    for (int i = 0; i < 200 && !(internals->cmd_sock_info && internals->cmd_sock_info->sock); ++i) {
        usleep(1000);
    }
    if (!internals->cmd_sock_info || !internals->cmd_sock_info->sock) {
        NB_MSG << channel_name << " has no command socket; channel thread not connecting\n";
        return;
    }
    NB_MSG << channel_name << " connecting to remote socket " << internals->cmd_sock_info->address
           << "\n";
    internals->command_sock = new zmq::socket_t(*MessagingInterface::getContext(), ZMQ_PAIR);
    internals->command_sock->connect(internals->cmd_sock_info->address.c_str());

    zmq::socket_t remote_sock(*MessagingInterface::getContext(), ZMQ_PAIR);
    char sock_crtl_name[20];
#ifdef __linux__
    snprintf(sock_crtl_name, 20, "inproc://s_%ld", microsecs());
#else
    snprintf(sock_crtl_name, 20, "inproc://s_%lld", microsecs());
#endif
    remote_sock.bind(sock_crtl_name);
    usleep(50);

    // start routine messages through the subscriber socket
    internals->router.setRemoteSocket(&communications_manager->subscriber());
    internals->router.setDropRemoteOnFull(true);
    internals->router.addRoute(MessageHeader::SOCK_CW, internals->command_sock);
    DBG_CHANNELS << "Clockwork command processor on other end of "
                 << internals->cmd_sock_info->address << "\n";
    internals->router.addRoute(MessageHeader::SOCK_CHAN, cmd_server);
    internals->router.addRoute(MessageHeader::SOCK_CTRL, ZMQ_PAIR, sock_crtl_name);

    //internals->router.addFilter(MessageHeader::SOCK_CW, new CommandLogFilter(this, "****** "));
    //internals->router.addFilter(MessageHeader::SOCK_CHAN, new CommandLogFilter(this, "------ "));
    //internals->router.addFilter(MessageHeader::SOCK_CTRL, new CommandLogFilter(this, "###### "));

    //internals->router.addFilter(MessageHeader::SOCK_REMOTE, new CommandLogFilter(this, "%%%%% "));

    //internals->router.addFilter(MessageHeader::SOCK_CHAN, new RemoteClockworkCommandFilter(this));

    long poll_timeout = 1;
    while (!aborted && communications_manager) {
        try {
            // Keep sockets moving even when the connection monitor is briefly
            // unhappy: previously checkConnections()==false skipped router.poll()
            // and CTRL handling entirely, so inbound "status" piled up in TCP
            // Recv-Q while WAITSTART never advanced.
            const bool links_up = communications_manager->checkConnections();
            internals->router.poll();

            // clients have a socket to setup the channel, servers do not need it
            int num_poll_items = 0;
            int subscriber_idx = 0;
            {
                if (items) {
                    delete[] items;
                }

                items = new zmq::pollitem_t[2];
                int idx = 0;
                if (isClient() && links_up) {
                    items[idx].socket = (void *)communications_manager->setup();
                    items[idx].events = ZMQ_POLLIN;
                    items[idx].revents = 0;
                    items[idx].fd = 0;
                    ++idx;
                }
                items[idx].socket = (void *)remote_sock;
                items[idx].events = ZMQ_POLLIN;
                items[idx].fd = 0;
                items[idx].revents = 0;
                subscriber_idx = idx;
                num_poll_items = ++idx;
            }

            try {
                int rc = zmq::poll(items, num_poll_items, poll_timeout);
                if (rc == 0) {
                    poll_timeout = links_up ? 20 : 50;
                    if (!links_up) {
                        usleep(20000);
                    }
                    continue;
                }
                else {
                    poll_timeout = 1;
                }
            }
            catch (const zmq::error_t &tex) {
                {
                    FileLogger fl(program_name);
                    fl.f() << channel_name << "Error polling channel port\n";
                }
            }

            if (items[subscriber_idx].revents & ZMQ_POLLERR) {
                {
                    FileLogger fl(program_name);
                    fl.f() << channel_name << " thread detected error on subscriber connection\n";
                }
            }

            if (!(items[subscriber_idx].revents & ZMQ_POLLIN) ||
                (items[subscriber_idx].revents & ZMQ_POLLERR)) {
                continue;
            }

            if (items[subscriber_idx].revents & ZMQ_POLLIN) {
                char *data = nullptr;
                size_t len;
                MessageHeader mh;
                //NB_MSG << "CTRL checking for command\n";
                if (safeRecv(remote_sock, &data, &len, false, 0, mh)) {
                    NB_MSG << "CTRL got command " << data << " header " << mh << "\n";
                    char buf[100];
                    if ((len == 4 && strncmp(data, "done", len) == 0) || (len == 6 && strncmp(data, "status", len) == 0)) {
                        buf[len] = 0;
                        snprintf(buf, 100, "Channel %s received %s from partner",
                                 channel_name.c_str(), data);
                        MessageLog::instance()->add(buf);
                        DBG_CHANNELS << buf << "\n";
                        checkStateChange(data);
                        if (isClient() && !mh.needsReply()) {
                            snprintf(buf, 100,
                                     "Error: Channel %s detected missing need reply on %s message",
                                     channel_name.c_str(), (data) ? data : "<empty>");
                            MessageLog::instance()->add(buf);
                            DBG_CHANNELS << buf << "\n";
                            mh.needReply(true);
                        }
                    }
                    else {
                        snprintf(buf, 100, "Channel %s received unexpected message %s from partner",
                                 channel_name.c_str(), data);
                        MessageLog::instance()->add(buf);
                        DBG_CHANNELS << buf << "\n";
                    }

                    if (mh.needsReply()) {
                        NB_MSG << channel_name << " sending reply as requested\n";
                        snprintf(buf, 100, "Channel %s sending 'ack' to '%s' message",
                                 channel_name.c_str(), (data) ? data : "<empty>");
                        MessageLog::instance()->add(buf);
                        mh.dest = MessageHeader::SOCK_CHAN;
                        mh.source = MessageHeader::SOCK_CTRL;
                        mh.needReply(false);
                        mh.start_time = microsecs();
                        safeSend(remote_sock, "ack", 3, mh);
                    }
                    delete[] data;
                }
            }
        }
        catch (const zmq::error_t &zex) {
            {
                FileLogger fl(program_name);
                fl.f() << "zmq exception in Channel " << channel_name << " "
                       << zmq_strerror(zmq_errno()) << "\n";
            }
        }
        catch (const std::exception &ex) {
            NB_MSG << "Channel " << channel_name << " saw exception " << ex.what() << "\n";
        }
    }
    delete sm;
}

void Channel::sendMessage(const char *msg, zmq::socket_t &sock) {
    char tnam[100];
    int pgn_rc = pthread_getname_np(pthread_self(), tnam, 100);
    assert(pgn_rc == 0);
    if (!internals->subscriber_thread) {
        //return ::sendMessage(msg, sock);
        safeSend(sock, msg, strlen(msg));
    }
    else {
        safeSend(*cmd_client, msg, strlen(msg));
    }
}

bool Channel::sendMessage(const char *msg, zmq::socket_t &sock, std::string &response,
                          MessageHeader &header) {
    char tnam[100];
    int pgn_rc = pthread_getname_np(pthread_self(), tnam, 100);
    assert(pgn_rc == 0);

    if (!internals->subscriber_thread) {
        DBG_CHANNELS << tnam << " Channel " << channel_name << " sendMessage() sending " << msg
                     << " directly\n";
        //return ::sendMessage(msg, sock, response, source);

        safeSend(sock, msg, strlen(msg), header);
        usleep(10);
        zmq::message_t resp;
        char *buf = nullptr;
        size_t len;
        if (safeRecv(sock, &buf, &len, true, 0, header)) {
            delete[] buf;
        }
    }
    else {
        DBG_CHANNELS << "Channel " << channel_name << " sendMessage() sending " << msg
                     << " through a channel thread\n";
        //NB_MSG << "Message header: " << header << "\n";
        safeSend(*cmd_client, msg, strlen(msg), header);
        char *response_buf = nullptr;
        size_t rlen;

        DBG_CHANNELS << "Channel " << channel_name << " sendMessage() waiting for response\n";
        if (safeRecv(*cmd_client, &response_buf, &rlen, true, 0, header)) {
            response = response_buf;
            delete[] response_buf;
            DBG_CHANNELS << "Channel " << channel_name << " sendMessage() got response " << response
                         << " for " << msg << " from a channel thread\n";
        }
    }
    return true;
}

std::string ChannelInternals::getCommandSocketName(bool client_endpoint) {
    if (command_sock_name.empty()) {
        char cmd_socket_name[100];
#ifdef __linux__
        snprintf(cmd_socket_name, 100, "inproc://s_%ld_cmd", microsecs());
#else
        snprintf(cmd_socket_name, 100, "inproc://s_%lld_cmd", microsecs());
#endif
        const char *end = (client_endpoint) ? "client" : "server";
        DBG_CHANNELS << "using " << cmd_socket_name << " for the " << end << " command socket\n";
        char *pos = strchr(cmd_socket_name, ':') + 1;
        while ((pos = strchr(pos, ':'))) {
            *pos = '-';
        }
        command_sock_name = cmd_socket_name;
    }
    return command_sock_name;
}

zmq::socket_t *Channel::createCommandSocket(bool client_endpoint) {
    std::string cmd_socket_name = internals->getCommandSocketName(client_endpoint);
    if (client_endpoint) {
        zmq::socket_t *sock = new zmq::socket_t(*MessagingInterface::getContext(), ZMQ_PAIR);
        sock->connect(cmd_socket_name.c_str());
        DBG_CHANNELS << channel_name << " connected channel command client\n";
        usleep(50);
        return sock;
    }
    else {
        zmq::socket_t *sock = new zmq::socket_t(*MessagingInterface::getContext(), ZMQ_PAIR);
        try {
            sock->bind(cmd_socket_name.c_str());
            int linger = 0;
            sock->setsockopt(ZMQ_LINGER, &linger, sizeof(linger));
            DBG_CHANNELS << channel_name << " bound channel command server\n";
            usleep(100);
            return sock;
        }
        catch (const std::exception &ex) {
            std::stringstream ss;
            ss << "Channel " << channel_name << " failed to bind command server socket: "
               << ex.what();
            MessageLog::instance()->add(ss.str());
            std::cerr << ss.str() << "\n";
            assert(false);
            return 0;
        }
    }
}

void Channel::startSubscriber() {
    std::string start_subs_thread_name = get_thread_name();
    if (start_subs_thread_name != internals->owning_thread_name) {
        NB_MSG << "Channel " << channel_name << " starting subscriber from thread "
                     << start_subs_thread_name << " owned by " << internals->owning_thread_name
                     << "\n";
        // TODO: assert(false);
    }

    assert(!communications_manager);
    assert(!definition()->isPublisher()); // publishers use startServer()

    internals->subscriber_thread = new boost::thread(boost::ref(*this));

    // create a socket to communicate with the newly started subscriber thread
    cmd_client = createCommandSocket(true);

    // start the subcriber thread
    DBG_CHANNELS << channel_name << " sending command start message\n";
    cmd_client->send("start", 5);
    char buf[100];
    DBG_CHANNELS << channel_name << " sent command start message\n";
    size_t buflen = cmd_client->recv(buf, 100);
    DBG_CHANNELS << channel_name << " command start message acknowledged\n";
    buf[buflen] = 0;

    connect_responder = new ChannelConnectMonitor(this);
    disconnect_responder = new ChannelDisconnectMonitor(this);
    if (isClient()) {
        communications_manager->monit_subs.addResponder(ZMQ_EVENT_CONNECTED, connect_responder);
    }
    else {
        communications_manager->monit_subs.addResponder(ZMQ_EVENT_ACCEPTED, connect_responder);
    }
    communications_manager->monit_subs.addResponder(ZMQ_EVENT_DISCONNECTED, disconnect_responder);
    DBG_CHANNELS << "Channel " << channel_name << " got response to start: " << buf << "\n";
}

// NOTE this method is not currently called
void Channel::stopSubscriber() {
    std::string stop_subs_thread_name = get_thread_name();
    if (stop_subs_thread_name != internals->owning_thread_name) {
        NB_MSG << "Channel " << channel_name << " stopping subscriber from thread "
                     << stop_subs_thread_name << " owned by " << internals->owning_thread_name
                     << "\n";
        // TODO: assert(false);
    }
    delete communications_manager;
    communications_manager = 0;
}

void Channel::initialiseChannels() {
    if (!all) {
        return;
    }
    setupCommandSockets();
}

void Channel::idle() {
    MachineInstance::idle();
}

void ChannelDefinition::instantiateInterfaces() {
    // find all machines listed in the updates clauses of channel definitions
    if (!all) {
        return; // no channel definitions to look through
    }
    std::map<std::string, ChannelDefinition *>::iterator iter = all->begin();
    while (iter != all->end()) {
        const std::pair<std::string, ChannelDefinition *> item = *iter++;
        std::map<std::string, Value>::iterator updated_machines =
            item.second->updates_names.begin();
        while (updated_machines != item.second->updates_names.end()) {
            const std::pair<std::string, Value> &instance_name = *updated_machines++;
            MachineInstance *found = MachineInstance::find(instance_name.first.c_str());
            if (!found) { // instantiate a shadow to represent this machine
                if (item.second) {
                    DBG_CHANNELS << "Instantiating SHADOW " << instance_name.first
                                 << " for Channel " << item.second->name << "\n";
                    MachineInstance *m = MachineInstanceFactory::create(
                        instance_name.first.c_str(), instance_name.second.asString().c_str(),
                        MachineInstance::MACHINE_SHADOW);
                    m->setDefinitionLocation("dynamic", 0);
                    m->requireAuthority(item.second->authority);
                    DBG_CHANNELS << "shadow " << instance_name.first << " requires authority "
                                 << item.second->authority << "\n";
                    MachineClass *mc = MachineClass::find(instance_name.second.asString().c_str());
                    m->setProperties(mc->getProperties());
                    m->setStateMachine(mc);
                    m->setValue("startup_enabled", Value{false});
                    machines[instance_name.first] = m;
                    ::machines[instance_name.first] = m;
                }
                else {
                    char buf[150];
                    snprintf(buf, 150, "Error: no interface named %s", item.first.c_str());
                    MessageLog::instance()->add(buf);
                    DBG_CHANNELS << buf << "\n";
                }
            }
        }
        std::map<std::string, Value>::iterator i_shared = item.second->shares_names.begin();
        while (i_shared != item.second->shares_names.end()) {
            const std::pair<std::string, Value> &instance_name = *i_shared++;
            MachineInstance *found = MachineInstance::find(instance_name.first.c_str());
            if (!found) { // instantiate a shadow to represent this machine
                if (item.second) {
                    DBG_CHANNELS << "instantiating shadow machine " << instance_name.second << "\n";
                    MachineInstance *m = MachineInstanceFactory::create(
                        instance_name.first.c_str(), instance_name.second.asString().c_str(),
                        MachineInstance::MACHINE_SHADOW);
                    m->setDefinitionLocation("dynamic", 0);
                    m->requireAuthority(item.second->authority);
                    DBG_CHANNELS << "shadow " << instance_name.first << " requires authority "
                                 << item.second->authority << "\n";
                    MachineClass *mc = MachineClass::find(instance_name.second.asString().c_str());
                    m->setProperties(mc->getProperties());
                    m->setStateMachine(mc);
                    m->setValue("startup_enabled", Value{false});
                    machines[instance_name.first] = m;
                    ::machines[instance_name.first] = m;
                }
                else {
                    char buf[150];
                    snprintf(buf, 150, "Error: no interface named %s", item.first.c_str());
                    MessageLog::instance()->add(buf);
                }
            }
        }
    }
    // channels automatically setup monitoring on machines they update
    // when the channel is instantiated. At startup, however, some machines
    // may not have been defined when the channel is created so we need
    // to do an extra pass here.
    Channel::setupAllShadows();
}

Channel *Channel::create(unsigned int port, ChannelDefinition *defn) {
    assert(defn);
    char channel_name[100];
    snprintf(channel_name, 100, "%s_%d", defn->name.c_str(), port);
    Channel *chn = new Channel(channel_name, defn->name);

    chn->setPort(port);
    chn->setDefinition(defn);
    chn->setDefinitionLocation("dynamic", 0);
    chn->setStateMachine(defn);
    if (defn->getThrottleTime()) {
        DBG_CHANNELS << " channel " << channel_name << " is throttled (" << defn->getThrottleTime()
                     << ")\n";
        chn->setThrottleTime(defn->getThrottleTime());
    }
    if (defn->monitors_exports) {
        chn->monitors_exports = true;
    }
    chn->modified();
    chn->setupShadows();
    chn->setupFilters();
    return chn;
}

void ChannelImplementation::modified() { last_modified = microsecs(); }

void ChannelImplementation::checked() { last_checked = microsecs(); }
#if 0
ChannelDefinition *ChannelDefinition::fromJSON(const char *json)
{
    cJSON *obj = cJSON_Parse(json);
    if (!obj) {
        return 0;
    }
    /*    std::map<std::string, Value> options;
    */
    cJSON *item = cJSON_GetObjectItem(obj, "identifier");
    std::string channel_name;
    if (item && item->type == cJSON_String) {
        channel_name = item->valuestring;
    }
    ChannelDefinition *defn = new ChannelDefinition(channel_name.c_str());
    defn->identifier = channel_name;
    item = cJSON_GetObjectItem(obj, "key");
    if (item && item->type == cJSON_String) {
        defn->setKey(item->valuestring);
    }
    item = cJSON_GetObjectItem(obj, "version");
    if (item && item->type == cJSON_String) {
        defn->setVersion(item->valuestring);
    }
    copyJSONArrayToSet(obj, "monitors", defn->monitors_names);
    copyJSONArrayToSet(obj, "monitors_patterns", defn->monitors_patterns);
    copyJSONArrayToMap(obj, "monitors_properties", defn->monitors_properties);
    item = cJSON_GetObjectItem(obj, "monitors_exports");
    if (item && item->type == cJSON_True) {
        defn->monitors_exports = true;
    }
    else if (item && item->type == cJSON_False) {
        defn->monitors_exports = false;
    }

    copyJSONArrayToMap(obj, "shares", defn->shares_names);
    copyJSONArrayToMap(obj, "updates", defn->updates_names);
    copyJSONArrayToSet(obj, "sends", defn->send_messages);
    copyJSONArrayToSet(obj, "receives", defn->recv_messages);
    cJSON_Delete(obj);
    return defn;
}

char *ChannelDefinition::toJSON()
{
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "identifier", this->name.c_str());
    cJSON_AddStringToObject(obj, "key", this->psk.c_str());
    cJSON_AddStringToObject(obj, "version", this->version.c_str());
    cJSON_AddItemToObject(obj, "monitors", StringSetToJSONArray(this->monitors_names));
    cJSON_AddItemToObject(obj, "monitors_patterns", StringSetToJSONArray(this->monitors_patterns));
    cJSON_AddItemToObject(obj, "monitors_properties", MapToJSONArray(this->monitors_properties));
    if (this->monitors_exports) {
        cJSON_AddTrueToObject(obj, "monitors_exports");
    }
    else {
        cJSON_AddFalseToObject(obj, "monitors_exports");
    }
    cJSON_AddItemToObject(obj, "shares", MapToJSONArray(this->shares_names));
    cJSON_AddItemToObject(obj, "updates", MapToJSONArray(this->updates_names, "channel_name", "type"));
    cJSON_AddItemToObject(obj, "sends", StringSetToJSONArray(this->send_messages));
    cJSON_AddItemToObject(obj, "receives", StringSetToJSONArray(this->recv_messages));
    char *str = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    return str;
}
#endif

MessageHandler::MessageHandler() : data(0), data_size(0) {}

MessageHandler::~MessageHandler() {
    if (data) {
        free(data);
    }
}

void MessageHandler::handleMessage(const char *buf, size_t len) {
    if (data) {
        free(data);
        data = 0;
        data_size = 0;
    }
    data = (char *)malloc(len);
    memcpy(data, buf, len);
}

#if 0
bool MessageHandler::receiveMessage(zmq::socket_t &sock)
{
    if (data) {
        free(data);
        data = 0;
        data_size = 0;
    }
    zmq::message_t update;
    if (sock.recv(&update, ZMQ_NOBLOCK)) {
        long len = update.size();
        data = (char *)malloc(len + 1);
        memcpy(data, update.data(), len);
        data[len] = 0;
        data_size = len + 1;
        return true;
    }
    return false;
}
#endif

Channel *Channel::find(const std::string &channel_name) {
    if (!all) {
        return 0;
    }
    std::map<std::string, Channel *>::iterator found = all->find(channel_name);
    if (found == all->end()) {
        return 0;
    }
    return (*found).second;
}

void Channel::remove(const std::string &channel_name) {
    if (!all) {
        return;
    }
    std::map<std::string, Channel *>::iterator found = all->find(channel_name);
    if (found == all->end()) {
        return;
    }
    all->erase(found);
}

void Channel::setDefinition(const ChannelDefinition *def) {
    definition_ = def;
    if (!def || def->isPublisher()) {
        return;
    }
    boost::mutex::scoped_lock lock(command_socket_mutex);
    if (!internals->cmd_sock_info) {
        DBG_CHANNELS << "creating command socket info for " << channel_name
                     << " while setting its definition\n";
        internals->cmd_sock_info = new CommandSocketInfo(this);
    }
}

bool Channel::hasCommandSocket() const {
    return internals && internals->cmd_sock_info && internals->cmd_sock_info->sock;
}

CommandSocketInfo *Channel::commandSocketInfo() const {
    return internals ? internals->cmd_sock_info : nullptr;
}

const std::string &Channel::commandSocketAddress() const {
    static const std::string empty;
    if (internals && internals->cmd_sock_info) {
        return internals->cmd_sock_info->address;
    }
    return empty;
}

void Channel::sendPropertyChangeMessage(MachineInstance *m, const std::string &channel_name,
                                        const Value &key, const Value &val, uint64_t auth) {
    const MachineClass *mc = m->getStateMachine();
    // Skip local/private fields, but not PERSISTENT OPTION fields (they are
    // non-column/local yet must still reach the persistence channel).
    if (definition()->hasFeature(ChannelDefinition::ReportLocalPropertyChanges) ||
        (mc && mc->local_properties.count(key.asString()) && !mc->propertyIsPersistent(key))) {
        return;
    }
    if (communications_manager) {
        std::string response;
        std::string cmd;
        if (!definition()->isPublisher()) {

            if (m->isShadow() && m->ownerChannel() == this) {
                if (auth) {
                    return; // do not reflect authorised property changes back to the owner
                }
                if (!m->getStateMachine()->property_names.count(key.asString())) {
                    return; //ignore properties no in the interface definition
                }
                cmd = MessageEncoding::encodeCommand("PROPERTY", Value{channel_name}, key, val,
                                                     Value{(int64_t)auth});
            }
            else {
                //NB_MSG << "using authority " << getAuthority()
                //<< " to set " << channel_name << "." << key << " to " << val << "\n";
                MachineClass *if_defn = definition()->interfaceFor(m->getName().c_str());
                assert(if_defn);
                if (if_defn && !if_defn->property_names.count(key.asString())) {
                    return; //ignore properties no in the interface definition
                }

                cmd = MessageEncoding::encodeCommand("PROPERTY", Value{channel_name}, key, val,
                                                     Value{definition()->getAuthority()});
            }
        }
        else { // publishers do not use the authority system
            cmd = MessageEncoding::encodeCommand("PROPERTY", Value{channel_name}, key, val);
        }
        MessageHeader mh(MessageHeader::SOCK_CW, MessageHeader::SOCK_CHAN, false);
        mh.start_time = microsecs();
        const bool publisher = definition()->isPublisher();
        if (isClient()) {
            if (communications_manager->setupStatus() == SubscriptionManager::e_done) {
                sendChannelOut(publisher, *cmd_client, cmd.c_str(), cmd.size(), mh);
            }
            else {
                DBG_CHANNELS << "Not sending '" << cmd
                             << "' since the subscriber is not connected yet\n";
            }
        }
        else if (communications_manager) {
            sendChannelOut(publisher, *cmd_client, cmd.c_str(), cmd.size(), mh);
        }
        else if (mif) {
            sendChannelOut(publisher, *mif->getSocket(), cmd.c_str(), cmd.size(), mh);
        }
        else {
            char buf[150];
            snprintf(buf, 150, "Warning: property %s.%s changed  but the channel is not connected",
                     m->getName().c_str(), key.asString().c_str());
            MessageLog::instance()->add(buf);
        }
    }
    else if (mif) {
        MessageHeader mh(MessageHeader::SOCK_CW, MessageHeader::SOCK_CHAN, false);
        mh.start_time = microsecs();
        std::string cmd =
            MessageEncoding::encodeCommand("PROPERTY", Value{channel_name}, key, val); // send command
        safeSend(*mif->getSocket(), cmd.c_str(), cmd.size(), mh);
    }
}

bool Channel::isLocalOrPrivate(const MachineInstance *machine, const Value &key) {
    if (!machine || !machine->getStateMachine()) {
        return false;
    }
    const MachineClass *mc = machine->getStateMachine();
    // PERSISTENT OPTION fields are non-column (marked local) but must still be
    // published to the persistence channel, so they are not "local" here.
    if (mc->propertyIsPersistent(key)) {
        return false;
    }
    return mc->propertyIsLocal(key) || mc->propertyIsPrivate(key);
}

void Channel::sendPropertyChange(MachineInstance *machine, const Value &key, const Value &val,
                                 uint64_t authority) {
    if (!all) {
        return;
    }
    std::string channel_name = machine->fullName();
    if (Channel::isLocalOrPrivate(machine, key)) {
        return;
    }
    std::map<std::string, Channel *>::iterator iter = all->begin();
    while (iter != all->end()) {
        Channel *chn = (*iter).second;
        iter++;
        if (!chn->definition()) {
            continue;
        }
        if (!chn->definition()->hasFeature(ChannelDefinition::ReportPropertyChanges)) {
            continue;
        }
        if (chn->current_state != ChannelImplementation::ACTIVE) {
            continue;
        }
        //if (machine->ownerChannel() == chn) continue; // shadows don't forward their properties back on their channel
        if (!chn->channel_machines.count(machine)) {
            continue;
        }
        if (chn->filtersAllow(machine)) {
            if (chn->throttle_time && machine->needsThrottle()) {
                DBG_CHANNELS << chn->getName() << " throttling " << machine->getName() << " " << key
                             << "\n";
                if (!chn->throttled_items[machine]) {
                    chn->throttled_items[machine] = new MachineRecord(machine);
                }
                chn->throttled_items[machine]->properties[key.asString()] = val;
            }
            else {
                const MachineClass *mc = machine->getStateMachine();
                if (chn->definition()->hasFeature(ChannelDefinition::ReportLocalPropertyChanges) ||
                    (mc && (mc->propertyIsPersistent(key) ||
                            (!mc->propertyIsLocal(key) && !mc->propertyIsPrivate(key))))) {
                    chn->sendPropertyChangeMessage(machine, machine->getName(), key, val,
                                                   authority);
                }
            }
        }
        else {
            DBG_CHANNELS << "filters do not allow " << channel_name << "\n";
        }
    }
}

// step through the list of properties that have been throttled on this channel
// and send the property change and/or the modbus update depending on channel features
void Channel::sendThrottledUpdates() {
    if (current_state != ChannelImplementation::ACTIVE) {
        return;
    }
    if (!communications_manager || communications_manager->monit_subs.disconnected()) {
        return;
    }
    bool do_modbus = definition()->hasFeature(ChannelDefinition::ReportModbusUpdates);
    bool do_properties = definition()->hasFeature(ChannelDefinition::ReportPropertyChanges);
    last_throttled_send = nowMicrosecs();
    std::map<MachineInstance *, MachineRecord *>::iterator iter = throttled_items.begin();
    while (iter != throttled_items.end()) {
        std::pair<MachineInstance *, MachineRecord *> item = *iter;
        if (do_properties || do_modbus) {
            if (do_properties) {
                std::map<std::string, Value> *props = &item.second->properties;
                std::map<std::string, Value>::iterator props_iter = props->begin();
                while (props_iter != props->end()) {
                    std::pair<std::string, Value> prop = *props_iter;
                    Value key(prop.first);
                    MachineInstance *mi(item.second->machine);
                    const MachineClass *mc = mi->getStateMachine();
                    if (definition()->hasFeature(ChannelDefinition::ReportLocalPropertyChanges) ||
                        (mc && (mc->propertyIsPersistent(key) || !mc->propertyIsLocal(key))))
                        sendPropertyChangeMessage(item.second->machine,
                                                  item.second->machine->getName(), key,
                                                  prop.second);
                    if (!do_modbus) {
                        props_iter = props->erase(props_iter);
                    }
                    else {
                        props_iter++;
                    }
                }
            }
            if (do_modbus) {
                std::map<std::string, Value> *props = &item.second->properties;
                std::map<std::string, Value>::iterator props_iter = props->begin();
                while (props_iter != props->end()) {
                    std::pair<std::string, Value> prop = *props_iter;
                    MachineRecord *m = item.second;
                    if (m && m->machine) {
                        m->machine->sendModbusUpdate(prop.first, prop.second);
                    }
                    else {
                        assert(false);
                    }
                    props_iter = props->erase(props_iter);
                }
            }
        }
        else {
            assert(false); // should not be here if we aren't doing properties or modbus messages
        }
        delete item.second;
        iter = throttled_items.erase(iter);
    }
}

// send the property changes that have been recorded for this machine
void Channel::sendPropertyChanges(MachineInstance *machine) {
    if (!all) {
        return;
    }
    std::string channel_name = machine->fullName();
    std::map<std::string, Channel *>::iterator iter = all->begin();
    while (iter != all->end()) {
        Channel *chn = (*iter).second;
        iter++;
        if (!chn->definition()) {
            continue;
        }
        bool do_modbus = chn->definition()->hasFeature(ChannelDefinition::ReportModbusUpdates);
        bool do_properties =
            chn->definition()->hasFeature(ChannelDefinition::ReportPropertyChanges);
        bool do_local_properties =
            chn->definition()->hasFeature(ChannelDefinition::ReportLocalPropertyChanges);
        if (chn->current_state == ChannelImplementation::DISCONNECTED) {
            continue;
        }
        if (!do_modbus && !do_properties) {
            continue;
        }

        if (!chn->channel_machines.count(machine)) {
            continue;
        }

        if (!chn->throttle_time) {
            continue;
        }

        std::map<MachineInstance *, MachineRecord *>::iterator found =
            chn->throttled_items.find(machine);
        if (chn->filtersAllow(machine) && found != chn->throttled_items.end()) {
            MachineRecord *mr = (*found).second;
            std::map<std::string, Value>::iterator iter = mr->properties.begin();
            while (iter != mr->properties.end()) {
                std::pair<std::string, Value> item = *iter;
                Value key(item.first);
                const MachineClass *mc = machine->getStateMachine();
                if (do_properties &&
                    (do_local_properties ||
                     (mc && (mc->propertyIsPersistent(key) || !mc->propertyIsLocal(key))))) {
                    chn->sendPropertyChangeMessage(machine, machine->getName(), key, item.second);
                }
                if (do_modbus) {
                    machine->sendModbusUpdate(item.first, item.second);
                }
                iter = mr->properties.erase(iter);
            }
            found = chn->throttled_items.erase(found);
            delete mr;
        }
        else {
            DBG_CHANNELS << "filters do not allow " << channel_name << "\n";
        }
    }
}

bool Channel::matches(MachineInstance *machine, const std::string &channel_name) {
    // the setupFilters() method will have added machines that are allowed on the channel
    if (channel_machines.count(machine)) {
        return true;
    }
    return false;
}

#if 0
bool Channel::patternMatches(const std::string &machine_name)
{
    // no match on channel_name but we still may match on pattern
    std::set<std::string>::iterator iter = monitors_patterns.begin();
    while (iter != monitors_patterns.end()) {
        const std::string &pattern = *iter++;
        rexp_info *rexp = create_pattern(pattern.c_str());
        if (!rexp->compilation_error) {
            if (execute_pattern(rexp, machine_name.c_str()) == 0) {
                release_pattern(rexp);
                return true;
            }
        }
        else {
            MessageLog::instance()->add(rexp->compilation_error->c_str());
            DBG_CHANNELS << "Channel error: " << channel_name << " " << *rexp->compilation_error << "\n";
            release_pattern(rexp);
            return false;
        }
    }
    return false;
}

bool Channel::doesUpdate() { return does_update; }

bool Channel::doesShare() { return does_share; }

bool Channel::doesMonitor()
{
    if (!does_monitor) {
        DBG_CHANNELS << channel_name << " does not monitor machines\n";
    }
    else {
        DBG_CHANNELS << channel_name << " monitoring " << channel_machines.size() << " machines\n";
    }
    return does_monitor;
}
#endif

bool Channel::filtersAllow(MachineInstance *machine) {
    // Private constants are runtime inputs, not observable state.  Do not publish
    // them even when a broad channel pattern (for example `.*`) selects them.
    if (machine->isPrivateConstant()) {
        return false;
    }
    if (!definition()->monitor_linked.empty() &&
        (machine->_type == "INPUTBIT" || machine->_type == "INPUTREGISTER")) {
        return false;
    }
    if ((definition()->monitors_exports || monitors_exports) && !machine->modbus_exports.empty()) {
        return true;
    }

    if (!matches(machine, channel_name)) {
        return false;
    }

    return true;
    /*
        if (monitors_names.empty() && monitors_patterns.empty() && monitors_properties.empty())
            return true;

        // apply channel specific filters
        size_t n = monitors_names.count(channel_name);
        if (!monitors_names.empty() && n)
            return true;

        // if patterns are given and this machine doesn't match anything else, we try patterns
        if (!monitors_patterns.empty()) {
            if (patternMatches(machine->getName()))
                return true;
        }

        // if properties are given and this machine doesn't match anything else, we try properties
        if (!monitors_properties.empty()) {
            // TBD check properties
        }
        return false;
    */
}

Channel *Channel::findByType(const std::string &kind) {
    if (!all) {
        return 0;
    }
    std::map<std::string, Channel *>::iterator iter = all->begin();
    while (iter != all->end()) {
        Channel *chn = (*iter).second;
        iter++;
        if (chn->_type == kind) {
            return chn;
        }
    }
    return 0;
}

bool Channel::throttledItemsReady(uint64_t now_usecs) const {
    return !throttled_items.empty() && now_usecs - last_throttled_send >= throttle_time;
}

void Channel::sendModbusUpdate(MachineInstance *machine, const std::string &property_name,
                               const Value &new_value) {
    char tnam[100];
    int pgn_rc = pthread_getname_np(pthread_self(), tnam, 100);
    assert(pgn_rc == 0);

    if (!all) {
        return;
    }
    std::map<std::string, Channel *>::iterator iter = all->begin();
    while (iter != all->end()) {
        Channel *chn = (*iter).second;
        iter++;
        if (!chn->definition()) {
            continue;
        }
        if (chn->current_state == ChannelImplementation::DISCONNECTED) {
            continue;
        }
        if (!chn->definition()->hasFeature(ChannelDefinition::ReportModbusUpdates)) {
            continue;
        }

        //TBD change modbus channels to send data using a guaranteed delivery method
        //currently modbus channels publish data to all connected channels.
        //

        if (chn->throttle_time && machine->needsThrottle()) {
            DBG_CHANNELS << chn->getName() << " throttling " << machine->getName() << " "
                         << property_name << "\n";
            if (!chn->throttled_items[machine]) {
                chn->throttled_items[machine] = new MachineRecord(machine);
            }
            chn->throttled_items[machine]->properties[property_name] = new_value;
        }
        else {
            machine->sendModbusUpdate(property_name, new_value);
        }
        //return; // since modbus channels are publishers we only need to send once
    }
}

void Channel::sendStateChange(MachineInstance *machine, std::string new_state, uint64_t auth) {
    char tnam[100];
    int pgn_rc = pthread_getname_np(pthread_self(), tnam, 100);
    assert(pgn_rc == 0);

    MachineShadowInstance *ms = dynamic_cast<MachineShadowInstance *>(machine);

    if (!all) {
        return;
    }
    std::string machine_name = machine->fullName();
    std::string cmdstr;

    std::map<std::string, Channel *>::iterator iter = all->begin();
    while (iter != all->end()) {
        Channel *chn = (*iter).second;
        iter++;
        if (!chn->definition()) {
            continue;
        }
        if (chn->current_state == ChannelImplementation::DISCONNECTED) {
            continue;
        }
        if (!chn->definition()->hasFeature(ChannelDefinition::ReportStateChanges)) {
            continue;
        }

        if (!chn->channel_machines.count(machine)) {
            continue;
        }

        // shadow machines use the authority provided by the caller to effect the
        // state change but 'real' devices escalate to the channel's authority to
        // make sure that shadow listen.

        if (chn->filtersAllow(machine)) {

            if (!chn->definition()->isPublisher()) {
                if (machine->isShadow()) {
                    if (machine->ownerChannel() == chn && auth) {
                        continue;
                    }
                    cmdstr = MessageEncoding::encodeState(machine_name, new_state, auth);
                }
                else {
                    //NB_MSG << "using authority " << chn->getAuthority()
                    //<< " to set " << machine_name << " to " << new_state << "\n";
                    cmdstr =
                        MessageEncoding::encodeState(machine_name, new_state, chn->getAuthority());
                }
            }
            else { // publisher channels do not use the authority parameter on state changes
                cmdstr = MessageEncoding::encodeState(machine_name, new_state);
            }

            if (!chn->isClient() && chn->communications_manager) {
                std::string response;
                MessageHeader mh(MessageHeader::SOCK_CW, MessageHeader::SOCK_CHAN, false);
                mh.start_time = microsecs();
                sendChannelOut(chn->definition()->isPublisher(), *chn->cmd_client, cmdstr.c_str(), cmdstr.size(), mh);
                //chn->sendMessage(cmdstr, *chn->cmd_client, response);
            }
            else if (chn->communications_manager &&
                     chn->communications_manager->setupStatus() == SubscriptionManager::e_done) {
                MessageHeader mh(MessageHeader::SOCK_CW, MessageHeader::SOCK_CHAN, false);
                mh.start_time = microsecs();
                sendChannelOut(chn->definition()->isPublisher(), *chn->cmd_client, cmdstr.c_str(), cmdstr.size(), mh);
            }
            else if (chn->mif) {
#if 0
                chn->mif->send(cmdstr);
#else
                MessageHeader mh(MessageHeader::SOCK_CW, MessageHeader::SOCK_CHAN, false);
                mh.start_time = microsecs();
                safeSend(*chn->mif->getSocket(), cmdstr, mh);
#endif
            }
            else {
                char buf[150];
                snprintf(buf, 150,
                         "Warning: machine %s changed state but the channel is not connected",
                         machine->getName().c_str());
                MessageLog::instance()->add(buf);
            }
        }
        else {
            DBG_CHANNELS << "filters do not allow " << machine_name << "\n";
        }
    }
}

void Channel::requestStateChange(MachineInstance *machine, std::string new_state, uint64_t auth) {
    // this is an instance based version of the above
    char tnam[100];
    int pgn_rc = pthread_getname_np(pthread_self(), tnam, 100);
    assert(pgn_rc == 0);

    MachineShadowInstance *ms = dynamic_cast<MachineShadowInstance *>(machine);

    std::string machine_name = machine->fullName();
    std::string cmdstr;

    Channel *chn = this;
    if (current_state == ChannelImplementation::DISCONNECTED) {
        return;
    }
    if (!definition()->hasFeature(ChannelDefinition::ReportStateChanges)) {
        return;
    }
    if (!channel_machines.count(machine)) {
        return;
    }

    // shadow machines use the authority provided by the caller to effect the
    // state change but 'real' devices escalate to the channel's authority to
    // make sure that shadow listen.

    if (filtersAllow(machine)) {

        if (!definition()->isPublisher()) {
            if (machine->isShadow()) {
                cmdstr = MessageEncoding::encodeState(machine_name, new_state, auth);
            }
            else {
                //NB_MSG << "using authority " << chn->getAuthority()
                //<< " to set " << machine_name << " to " << new_state << "\n";
                cmdstr = MessageEncoding::encodeState(machine_name, new_state, chn->getAuthority());
            }
        }
        else { // publisher channels do not use the authority parameter on state changes
            cmdstr = MessageEncoding::encodeState(machine_name, new_state);
        }

        if (!isClient() && communications_manager) {
            std::string response;
            MessageHeader mh(MessageHeader::SOCK_CW, MessageHeader::SOCK_CHAN, false);
            mh.start_time = microsecs();
            safeSend(*cmd_client, cmdstr, mh);
        }
        else if (communications_manager &&
                 communications_manager->setupStatus() == SubscriptionManager::e_done) {

            if (!definition()->isPublisher()) {
                std::string response;
                MessageHeader mh(MessageHeader::SOCK_CW, MessageHeader::SOCK_CHAN, false);
                mh.start_time = microsecs();
                safeSend(*cmd_client, cmdstr, mh);
                //DBG_CHANNELS << tnam << ": channel " << chn->channel_name << " got response: " << response << "\n";
            }
            else {
                MessageHeader mh(MessageHeader::SOCK_CW, MessageHeader::SOCK_CHAN, false);
                mh.start_time = microsecs();
                safeSend(*cmd_client, cmdstr, mh);
            }
        }
        else if (mif) {
            mif->send(cmdstr.c_str());
        }
        else {
            char buf[150];
            snprintf(buf, 150, "Warning: machine %s changed state but the channel is not connected",
                     machine->getName().c_str());
            MessageLog::instance()->add(buf);
        }
    }
    else {
        DBG_CHANNELS << "filters do not allow " << machine_name << "\n";
    }
}

void Channel::sendCommand(MachineInstance *machine, std::string command, std::list<Value> *params,
                          MessageHeader mh) {
    char tnam[100];
    int pgn_rc = pthread_getname_np(pthread_self(), tnam, 100);
    assert(pgn_rc == 0);

    if (!all) {
        return;
    }
    if (machine->isShadow()) {
        DBG_CHANNELS << " redirecting " << command << " to " << machine->getName()
                     << " owner channel\n";
        Channel *chn = machine->ownerChannel();
        if (!chn) {
            return; // not connected
        }
        if (chn->current_state == ChannelImplementation::DISCONNECTED) {
            return;
        }
        if (command == "UPDATE") {
            assert(false);
            return; // there should be no way for modbus updates to go to shadows
        }
        std::string cmd;
        if (params) { cmd = MessageEncoding::encodeCommand(command, *params); }// send command
        else {
            std::list<Value> empty;
            cmd = MessageEncoding::encodeCommand(command, empty); // send command
        }
        DBG_CHANNELS << "Channel " << chn->channel_name << " sending " << cmd << "\n";
        MessageHeader mh(MessageHeader::SOCK_CW, MessageHeader::SOCK_CHAN, false);
        mh.start_time = microsecs();
        //chn->sendMessage(cmd, *chn->cmd_server, response, mh);//setup()
        if (!chn->isClient() && chn->communications_manager) {
            safeSend(*chn->cmd_client, cmd, mh);
        }
        else if (chn->communications_manager &&
                 chn->communications_manager->setupStatus() == SubscriptionManager::e_done) {
            safeSend(*chn->cmd_client, cmd, mh);
        }
        else {
            std::stringstream ss;
            ss << "Warning: machine " << machine->getName() << " wanted to send '" << cmd
               << "' but couldn't\n";
            MessageLog::instance()->add(ss.str());
        }
    }
    else {
        DBG_CHANNELS << " sending " << command << " to channels that monitor " << machine->getName()
                     << "\n";
        std::string channel_name = machine->fullName();
        std::map<std::string, Channel *>::iterator iter = all->begin();
        while (iter != all->end()) {
            Channel *chn = (*iter).second;
            iter++;
            if (chn->current_state == ChannelImplementation::DISCONNECTED) {
                continue;
            }
            if (command == "UPDATE" &&
                !chn->definition()->hasFeature(ChannelDefinition::ReportModbusUpdates)) {
                continue;
            }

            if (!chn->channel_machines.count(machine)) {
                continue;
            }
            if (chn->filtersAllow(machine)) {
                if ((!chn->isClient() && chn->communications_manager) ||
                    (chn->isClient() && chn->communications_manager &&
                     chn->communications_manager->setupStatus() == SubscriptionManager::e_done)) {
                    std::string response;
                    std::string cmd;
                    if (params) {
                        cmd = MessageEncoding::encodeCommand(command, *params); // send command
                    }
                    else {
                        std::list<Value> empty;
                        cmd = MessageEncoding::encodeCommand(command, empty); // send command
                    }
                    DBG_CHANNELS << "Channel " << chn->channel_name << " sending " << cmd << "\n";
                    MessageHeader mh(MessageHeader::SOCK_CW, MessageHeader::SOCK_CHAN, false);
                    mh.start_time = microsecs();
                    //chn->sendMessage(cmd, *chn->cmd_server, response, mh);//setup()
                    sendChannelOut(chn->definition()->isPublisher(), *chn->cmd_server, cmd.c_str(), cmd.size(), mh);
                }
                else if (chn->mif) {
                    std::string cmd;
                    if (params) {
                        cmd = MessageEncoding::encodeCommand(command, *params); // send command
                    }
                    else {
                        std::list<Value> empty;
                        cmd = MessageEncoding::encodeCommand(command, empty); // send command
                    }
                    DBG_CHANNELS << "Channel " << chn->channel_name << " sending " << cmd << "\n";
                    MessageHeader mh(MessageHeader::SOCK_CW, MessageHeader::SOCK_CHAN, false);
                    mh.start_time = microsecs();
                    sendChannelOut(chn->definition()->isPublisher(), *chn->mif->getSocket(), cmd.c_str(), cmd.size(), mh);
                }
                else {
                    char buf[150];
                    snprintf(buf, 150,
                             "Warning: machine %s should send %s but the channel is not connected",
                             machine->getName().c_str(), command.c_str());
                    MessageLog::instance()->add(buf);
                    //NB_MSG << buf << "\n";
                }
            }
            else {
                DBG_CHANNELS << "message on channel " << chn->channel_name
                             << " skipped as it does not match filters\n";
            }
        }
    }
}

void ChannelDefinition::setKey(const char *s) { psk = s; }

void ChannelDefinition::setIdent(const char *s) { identifier = s; }
void ChannelDefinition::setVersion(const char *s) { version = s; }
void ChannelDefinition::addShare(const char *nm, const char *if_nm) {
    shares_names[nm] = if_nm;
    modified();
}
void ChannelImplementation::addMonitor(const char *s) {
    DBG_CHANNELS << "add monitor for " << s << "\n";
    // if this channel_name had previously been removed there may be a filter for it so we remove that
    std::string pat = "^";
    pat += s;
    pat += "$";
    if (ignores_patterns.count(pat)) {
        DBG_CHANNELS << "removing ignores pattern " << pat << "\n";
        ignores_patterns.erase(pat);
    }
    monitors_names.insert(s);
    modified();
}
void ChannelImplementation::addIgnorePattern(const char *s) {
    DBG_CHANNELS << "adding " << s << " to ignore pattern list\n";
    ignores_patterns.insert(s);
    modified();
}
void ChannelImplementation::removeIgnorePattern(const char *s) {
    DBG_CHANNELS << "remove " << s << " from ignore list\n";
    ignores_patterns.erase(s);
    modified();
}
void ChannelImplementation::removeMonitor(const char *s) {
    DBG_CHANNELS << s;
    if (monitors_names.count(s)) {
        monitors_names.erase(s);
        modified();
        DBG_CHANNELS << "removed monitor for " << s << "\n";
    }
    else {
        DBG_CHANNELS << "remove monitor for " << s << "...not found adding ignore pattern\n";
        std::string pattern = "^";
        pattern += s;
        pattern += "$";
        addIgnorePattern(pattern.c_str());
        modified();
    }
}
void ChannelImplementation::addMonitorPattern(const char *s) {
    if (ignores_patterns.count(s)) {
        ignores_patterns.erase(s);
        modified();
    }
    if (!monitors_patterns.count(s)) {
        monitors_patterns.insert(s);
        modified();
    }
}
void ChannelImplementation::addMonitorProperty(const char *key, const Value &val) {
    monitors_properties[key] = val;
    modified();
}
void ChannelImplementation::removeMonitorProperty(const char *key, const Value &val) {
    monitors_properties.erase(key);
    modified();
    //TBD Bug here, we should be using a set< pair<string, Value> >, not a map
}
void ChannelImplementation::addMonitorExports() {
    if (!monitors_exports) {
        monitors_exports = true;
        modified();
    }
}
void ChannelImplementation::removeMonitorExports() {
    if (monitors_exports) {
        monitors_exports = false;
        modified();
    }
}

void ChannelImplementation::addMonitorLinkedTo(const char *machine_name) {
    if (monitor_linked.count(machine_name) == 0) {
        monitor_linked.insert(machine_name);
        modified();
    }
}

void ChannelImplementation::removeMonitorPattern(const char *s) {
    if (monitors_patterns.count(s) > 0) {
        monitors_patterns.erase(s);
        modified();
    }
    else {
        DBG_CHANNELS << " adding ignore pattern for " << s << "\n";
        ignores_patterns.insert(s);
        modified();
    }
}
void ChannelDefinition::addUpdates(const char *nm, const char *if_nm) {
    updates_names[nm] = if_nm;
    modified();
}
void ChannelDefinition::addShares(const char *nm, const char *if_nm) {
    shares_names[nm] = if_nm;
    modified();
}
void ChannelDefinition::addSendName(const char *s) {
    send_messages.insert(s);
    modified();
}
void ChannelDefinition::addReceiveName(const char *s) {
    recv_messages.insert(s);
    modified();
}
void ChannelDefinition::addOptionName(const char *n, Value &v) {
    options[n] = v;
    modified();
}

/*  When a channel is created and connected, instances of updated machines on that channel are enabled.
*/
#include "EnableAction.h"

void Channel::forEachOwnedShadow(const std::function<void(MachineShadowInstance *, uint64_t)> &op) {
    std::map<std::string, Value>::const_iterator iter = definition()->updates_names.begin();
    while (iter != definition()->updates_names.end()) {
        const std::pair<std::string, Value> item = *iter++;
        MachineInstance *m = MachineInstance::find(item.first.c_str());
        MachineShadowInstance *ms = dynamic_cast<MachineShadowInstance *>(m);
        if (!ms) {
            continue;
        }
        uint64_t machine_auth = ms->ownerChannel() ? ms->ownerChannel()->definition()->authority
                                                   : definition()->authority;
        if ((isClient() && authority == machine_auth) ||
            (definition()->authority == machine_auth)) {
            op(ms, machine_auth);
        }
    }
    iter = definition()->shares_names.begin();
    while (iter != definition()->shares_names.end()) {
        const std::pair<std::string, Value> item = *iter++;
        MachineInstance *m = MachineInstance::find(item.first.c_str());
        MachineShadowInstance *ms = dynamic_cast<MachineShadowInstance *>(m);
        if (!ms) {
            continue;
        }
        uint64_t machine_auth = ms->ownerChannel() ? ms->ownerChannel()->definition()->authority
                                                   : definition()->authority;
        if (authority == machine_auth) {
            op(ms, machine_auth);
        }
    }
}

// A mirror is disabled when the channel leaves ACTIVE and enabled again from
// CONNECTED/WAITSTART. Both are transitions, so a channel that is already ACTIVE
// can be left holding disabled mirrors by anything that disables them, with no
// transition afterwards to put them back. Disabled mirrors ignore state changes
// and calls to them fail, while the channel still reports ACTIVE.
//
// Cheap liveness reconcile, run from the housekeeping loop: while ACTIVE,
// re-enable any owned mirror that is disabled, and say so once. Throttled, and
// silent when nothing is wrong.
void Channel::reconcileShadows() {
    // Runs from the housekeeping loop for every channel, including one whose
    // definition has not been bound yet.
    if (!definition() || current_state != ChannelImplementation::ACTIVE) {
        return;
    }
    const uint64_t now = nowMicrosecs();
    if (last_shadow_reconcile_us_ != 0 &&
        now - last_shadow_reconcile_us_ < shadow_reconcile_interval_us_) {
        return;
    }
    last_shadow_reconcile_us_ = now;

    std::list<std::string> reenabled;
    std::list<std::string> untaught;
    forEachOwnedShadow([this, &reenabled, &untaught](MachineShadowInstance *ms, uint64_t) {
        if (!ms->enabled()) {
            reenabled.push_back(ms->getName());
            // The same action enableShadows() queues: it resolves the name and enables.
            EnableActionTemplate ea(ms->getName().c_str());
            enqueueAction(ea.factory(ms));
            return;
        }
        if (!ms->everTaught()) {
            // Enabled, so it accepts what arrives, but no state has ever reached
            // it: it is sitting on its machine INITIAL state, which is neither the
            // interface default nor the peer's value.
            untaught.push_back(ms->getName());
        }
    });

    if (!reenabled.empty()) {
        std::stringstream ss;
        ss << "Channel " << channel_name << " is ACTIVE; re-enabling disabled mirror(s):";
        for (const std::string &n : reenabled) {
            ss << " " << n;
        }
        MessageLog::instance()->add(ss.str().c_str());
        DBG_CHANNELS << ss.str() << "\n";
        modified();
    }

    if (!untaught.empty() && !shadow_untaught_reported_) {
        // One line per handshake, bounded by the number of mirrors. This is the
        // line whose absence left a stale mirror invisible for hours: the link
        // reports ACTIVE/ok the whole time.
        shadow_untaught_reported_ = true;
        std::stringstream ss;
        ss << "Channel " << channel_name
           << " is ACTIVE but mirror(s) have never received a state from the peer:";
        for (const std::string &n : untaught) {
            ss << " " << n;
        }
        MessageLog::instance()->add(ss.str().c_str());
        DBG_CHANNELS << ss.str() << "\n";
    }
}

uint64_t Channel::shadowResyncPeriodUs() const {
    // OPTION shadow_resync <seconds>; 0 disables the periodic re-assert.
    if (!definition()) {
        return shadow_resync_default_us_;
    }
    int64_t secs = 0;
    Value v = definition()->getValue("shadow_resync");
    if (!v.asInteger(secs) || secs < 0) {
        return shadow_resync_default_us_;
    }
    return static_cast<uint64_t>(secs) * 1000000ull;
}

// A mirror is reconciled on exactly two occasions: the channel entering ACTIVE,
// and a live state/property change at the owner. An owner that holds its value
// for hours (a block flag that stays off, a guard that stays true) therefore
// never re-teaches a mirror that missed the handshake picture -- which is how a
// mirror stays wrong for a day while the channel reports ACTIVE.
//
// Re-assert this channel's own picture slowly. It is idempotent and silent at
// the receiving end: setState() returns immediately for an identical state and
// setValue() reports "already the same" without notifying anyone, so there are
// no sampler rows and no dependant wake-ups.
bool Channel::shadowResyncDue(uint64_t now) const {
    if (!definition() || current_state != ChannelImplementation::ACTIVE) {
        return false;
    }
    if (definition()->isPublisher()) {
        return false;
    }
    const uint64_t period = shadowResyncPeriodUs();
    if (period == 0) {
        return false;
    }
    if (last_shadow_assert_us_ == 0) {
        // Nothing sent yet since entering ACTIVE (the entry clears the stamp).
        return true;
    }
    return now - last_shadow_assert_us_ >= period;
}

void Channel::assertShadowStates() {
    const uint64_t now = nowMicrosecs();
    if (!shadowResyncDue(now)) {
        return;
    }
    // One picture in flight at a time: the handshake path uses this same action.
    if (executingCommand()) {
        return;
    }
    if (!cmd_client) {
        // No command socket to send on. A channel that reaches ACTIVE has one;
        // without it there will never be a send, so do not retry every pass.
        last_shadow_assert_us_ = now;
        return;
    }
    last_shadow_assert_us_ = now;
    // Drop the actions that pull a handshake forward (UPLOADING->DOWNLOADING,
    // client->ACTIVE): this is a refresh, not a handshake.
    SyncRemoteStatesActionTemplate srsat(this, cmd_client, false);
    enqueueAction(srsat.factory(this));
}

static void applyOneStagedShadow(MachineShadowInstance *ms, uint64_t authority) {
    ms->applyStagedRemote(authority);
}

static void revertOneShadow(MachineShadowInstance *ms, uint64_t authority) {
    ms->revertShadowToDefaults(authority);
}

void Channel::applyStagedShadows() { forEachOwnedShadow(applyOneStagedShadow); }

void Channel::revertShadowsToDefaults() { forEachOwnedShadow(revertOneShadow); }

void Channel::enableShadows() {
    // enable all machines that are owned by this channel
    // don't perform the enable operation here though,
    // queue them for later

    // shadow devices on the client side need to have their authorisation key set
    // to the same as devices on the server side.
    if (isClient()) {
        authority = communications_manager->authority;
    }
    std::map<std::string, Value>::const_iterator iter = definition()->updates_names.begin();
    while (iter != definition()->updates_names.end()) {
        const std::pair<std::string, Value> item = *iter++;
        MachineInstance *m = MachineInstance::find(item.first.c_str());
        MachineShadowInstance *ms = dynamic_cast<MachineShadowInstance *>(m);
        if (ms) {
            uint64_t machine_auth = ms->ownerChannel()->definition()->authority;
            if (definition()->updates_names.count(ms->getName())) {
                ms->requireAuthority(machine_auth);
            }
            if ((isClient() && authority == machine_auth) ||
                (definition()->authority == machine_auth)) {
                DBG_CHANNELS << "Channel " << channel_name << " enabling shadow machine "
                             << ms->getName() << "\n";
                if (channel_machines.count(ms) == 0) {
                    channel_machines.insert(
                        ms); // ensure the channel is linked to the shadow machine
                    modified();
                }
                EnableActionTemplate ea(ms->getName().c_str());
                enqueueAction(ea.factory(ms));
            }
        }
    }
    iter = definition()->shares_names.begin();
    while (iter != definition()->shares_names.end()) {
        const std::pair<std::string, Value> item = *iter++;
        MachineInstance *m = MachineInstance::find(item.first.c_str());
        MachineShadowInstance *ms = dynamic_cast<MachineShadowInstance *>(m);
        if (ms) {
            uint64_t machine_auth = ms->ownerChannel()->definition()->authority;
            if (isClient()) {
                ms->requireAuthority(machine_auth);
            }
            if (authority == machine_auth) {
                DBG_CHANNELS << "Channel " << channel_name << " enabling shadow machine "
                             << ms->getName() << "\n";
                if (channel_machines.count(ms) == 0) {
                    channel_machines.insert(
                        ms); // ensure the channel is linked to the shadow machine
                    modified();
                }
                EnableActionTemplate ea(ms->getName().c_str());
                enqueueAction(ea.factory(ms));
            }
        }
    }
}

void Channel::disableShadows() {
    // A disconnected shadow must not retain the last state advertised by its peer.
    // Restore the interface INITIAL state before disabling it.  Since the channel is
    // already DISCONNECTED (or stopping), this local reset cannot be echoed upstream.
    auto resetAndDisable = [this](MachineShadowInstance *ms, uint64_t machine_auth) {
        MachineClass *machine_class = ms->getStateMachine();
        const State *initial = machine_class
                                   ? machine_class->findState(machine_class->initial_state)
                                   : nullptr;
        if (initial) {
            Action::Status status = ms->setState(*initial, machine_auth, false);
            if (status != Action::Complete) {
                auto &log = MessageLog::instance()->get_stream();
                log << "Error: Channel " << channel_name << " could not reset shadow "
                    << ms->getName() << " to initial state " << initial->getName();
                MessageLog::instance()->release_stream();
            }
        }
        else {
            auto &log = MessageLog::instance()->get_stream();
            log << "Error: Channel " << channel_name << " shadow " << ms->getName()
                << " has no valid initial state";
            MessageLog::instance()->release_stream();
        }
        ms->disable();
    };

    // disable all machines that are owned by this channel
    std::map<std::string, Value>::const_iterator iter = definition()->updates_names.begin();
    while (iter != definition()->updates_names.end()) {
        const std::pair<std::string, Value> item = *iter++;
        MachineInstance *m = MachineInstance::find(item.first.c_str());
        MachineShadowInstance *ms = dynamic_cast<MachineShadowInstance *>(m);
        if (ms) {
            uint64_t machine_auth = ms->ownerChannel()->definition()->authority;
            if ((isClient() && authority == machine_auth) ||
                (definition()->authority == machine_auth)) {
                DBG_CHANNELS << "Channel " << channel_name << " disabling shadow machine "
                             << ms->getName() << "\n";
                resetAndDisable(ms, machine_auth);
            }
        }
    }
    iter = definition()->shares_names.begin();
    while (iter != definition()->shares_names.end()) {
        const std::pair<std::string, Value> item = *iter++;
        MachineInstance *m = MachineInstance::find(item.first.c_str());
        MachineShadowInstance *ms = dynamic_cast<MachineShadowInstance *>(m);
        if (ms) {
            uint64_t machine_auth = ms->ownerChannel()->definition()->authority;
            if (authority == machine_auth) {
                DBG_CHANNELS << "Channel " << channel_name << " disabling shadow machine "
                             << ms->getName() << "\n";
                resetAndDisable(ms, machine_auth);
            }
        }
    }
}

void Channel::setupShadows() {
    // decide if the machines updated on this channel are instantiated as
    // normal machines and if so, publish their changes to this channel.
    if (!definition_) {
        definition_ = ChannelDefinition::find(this->_type.c_str());
    }
    if (!definition_) {
        char buf[150];
        snprintf(buf, 150, "Error: channel definition %s for %s could not be found",
                 channel_name.c_str(), _type.c_str());
        MessageLog::instance()->add(buf);
        return;
    }

    std::map<std::string, Value>::const_iterator iter = definition()->updates_names.begin();
    while (iter != definition()->updates_names.end()) {
        const std::pair<std::string, Value> item = *iter++;
        MachineInstance *m = MachineInstance::find(item.first.c_str());
        MachineShadowInstance *ms = dynamic_cast<MachineShadowInstance *>(m);
        if (m && !ms) { // this machine is not a shadow.
            if (!channel_machines.count(m)) {
                m->publish();
                channel_machines.insert(m);
                modified();
            }
        }
        else if (m) {
            m->publish();
            // this machine is a shadow
            DBG_CHANNELS << "Channel " << channel_name << " adding shadow machine " << m->getName()
                         << "\n";
            channel_machines.insert(m);
            modified();
            m->owner_channel = this;
        }
    }

    iter = definition()->shares_names.begin();
    while (iter != definition()->shares_names.end()) {
        const std::pair<std::string, Value> item = *iter++;
        MachineInstance *m = MachineInstance::find(item.first.c_str());
        MachineShadowInstance *ms = dynamic_cast<MachineShadowInstance *>(m);
        if (m && !ms) { // this machine is not a shadow.
            if (!channel_machines.count(m)) {
                m->publish();
                channel_machines.insert(m);
                modified();
            }
        }
        else if (m) {
            // this machine is a shadow
        }
    }

    // An in-process tree rebuild recreates every mirror. If this channel is
    // already ACTIVE no transition follows, so new mirrors would stay disabled
    // and untaught. Re-check both on the next housekeeping pass.
    if (current_state == ChannelImplementation::ACTIVE) {
        last_shadow_reconcile_us_ = 0;
        last_shadow_assert_us_ = 0;
        shadow_untaught_reported_ = false;
    }

    //- TBD should this only subscribe if channel monitors a machine?
}

CommandSocketInfo::CommandSocketInfo(Channel *chn) : sock(0), index(0) {
    chn_scoped_lock lock("construct CommandSocketInfo", mutex);
    index = ++last_idx;
    char buf[50];
    snprintf(buf, 50, "inproc://chn_%d", index);
    address = buf;
    sock = new zmq::socket_t(*MessagingInterface::getContext(), ZMQ_PAIR);
    try {
        sock->bind(buf);
        usleep(50);
    }
    catch (const zmq::error_t &zex) {
        char errmsg[150];
        snprintf(errmsg, 150, "Exception binding a command socket for %s: %s",
                 chn->getName().c_str(), buf);
        MessageLog::instance()->add(errmsg);
        NB_MSG << errmsg << "\n";
    }
    DBG_CHANNELS << "Bound command channel socket (processing side) of " << chn->getName() << " to "
                 << buf << " at index " << index << "\n";
}

CommandSocketInfo::~CommandSocketInfo() {
    if (sock) {
        int linger = 0;
        try {
            sock->setsockopt(ZMQ_LINGER, &linger, sizeof(linger));
        }
        catch (const zmq::error_t &) {
        }
        delete sock;
        sock = 0;
    }
}

void Channel::setupCommandSockets() {
    if (!all) {
        return;
    }
    ProcessingThread *pt = ProcessingThread::instance();
    if (!pt) {
        return;
    }
    boost::mutex::scoped_lock lock(command_socket_mutex);
    char tnam[100];
    pthread_getname_np(pthread_self(), tnam, 100);
    bool created = false;
    std::map<std::string, Channel *>::iterator iter = all->begin();
    while (iter != all->end()) {
        const std::pair<std::string, Channel *> &item = *iter++;
        Channel *chn = item.second;
        if (!chn->definition()) {
            DBG_CHANNELS << "channel " << chn->getName()
                         << " does not have a definition structure.. skipping\n";
            continue;
        }
        if (chn->definition()->isPublisher()) {
            DBG_CHANNELS << chn->channel_name << " s a publisher. not using a command socket\n";
            continue;
        }
        if (!chn->internals->cmd_sock_info) {
            try {
                chn->internals->cmd_sock_info = new CommandSocketInfo(chn);
                created = true;
                DBG_CHANNELS << tnam << " " << chn->channel_name << " remote end bound to socket "
                             << chn->internals->cmd_sock_info->address << "\n";
            }
            catch (std::exception &ex) {
                std::stringstream ss;
                ss << "setupCommandSockets " << ex.what();
                MessageLog::instance()->add(ss.str());
                std::cerr << ss.str() << "\n";
                continue;
            }
        }
        pt->addCommandChannel(chn->internals->cmd_sock_info);
    }
    if (created) {
        NB_MSG << tnam << " setting up command sockets\n";
    }
}

// This method is executed on the main thread
void Channel::handleChannels() {
    if (!all) {
        return;
    }
    uint64_t now = nowMicrosecs();
    std::map<std::string, Channel *>::iterator iter = all->begin();
    while (iter != all->end()) {
        const std::pair<std::string, Channel *> &item = *iter++;
        Channel *chn = item.second;
        chn->setupFilters();
        chn->checkCommunications();
        chn->reconcileShadows();
        chn->assertShadowStates();
        if (chn->throttledItemsReady(now)) {
            chn->sendThrottledUpdates();
        }
    }
}

void Channel::enable() {
    if (enabled()) {
        DBG_CHANNELS << "Channel " << channel_name << " is already enabled\n";
    }
    else {
        MachineInstance::enable();
    }
}

void Channel::disable() {}

// This method is executed on the main thread
void Channel::checkCommunications() {
#if 0
    char tnam[100];
    int pgn_rc = pthread_getname_np(pthread_self(), tnam, 100);
    assert(pgn_rc == 0);
    DBG_CHANNELS << "Channel " << channel_name << " checkCommunications on thread " << tnam << "\n";
#endif
    if (!communications_manager) {
        return;
    }
    if (!communications_manager->ready()) {
        return;
    }
    //bool ok = communications_manager->checkConnections();
    if (communications_manager->monit_setup->disconnected() ||
        communications_manager->monit_subs.disconnected()) {
        if (isClient()) {
            if (communications_manager->monit_setup->disconnected() &&
                current_state != ChannelImplementation::DISCONNECTED) {
                setState(ChannelImplementation::DISCONNECTED);
            }
            else if (!communications_manager->monit_setup->disconnected()) {
                if (communications_manager->setupStatus() ==
                        SubscriptionManager::e_waiting_connect &&
                    current_state != ChannelImplementation::CONNECTING) {
                    setState(ChannelImplementation::CONNECTING);
                }
            }
        }
        return;
    }
    if (current_state == ChannelImplementation::DISCONNECTED) {
        setState(ChannelImplementation::CONNECTED);
    }
    else if (current_state == ChannelImplementation::CONNECTED ||
             current_state == ChannelImplementation::CONNECTING) {
        if (isClient()) {
            setState(ChannelImplementation::DOWNLOADING);
        }
        else {
            setState(ChannelImplementation::UPLOADING);
        }
    }
    else if (isClient() && current_state == ChannelImplementation::DOWNLOADING) {
        // Reliable handshake: resend "status" until the server advances us.
        maybeRetryClientHandshakeStatus();
    }
    else if (!isClient() && current_state == ChannelImplementation::WAITSTART &&
             pending_client_status_) {
        // Apply latched status if WAITSTART entry missed it (ordering edge).
        pending_client_status_ = false;
        char buf[160];
        snprintf(buf, sizeof(buf),
                 "Channel %s: applying latched client 'status' while WAITSTART",
                 channel_name.c_str());
        MessageLog::instance()->add(buf);
        DBG_CHANNELS << buf << "\n";
        setState(ChannelImplementation::UPLOADING);
    }
    else if (!isClient() && current_state == ChannelImplementation::ACTIVE &&
             active_status_first_us_ != 0) {
        // Quiet gap drops one late status. Status that keeps arriving is one
        // re-handshake. Duplicate status during the following UPLOADING is
        // already ignored.
        const uint64_t now = microsecs();
        if ((now - active_status_last_us_) >= active_status_quiet_us_) {
            active_status_first_us_ = 0;
            active_status_last_us_ = 0;
        }
        else if ((now - active_status_first_us_) >= active_status_sustain_us_ &&
                 (now - active_status_last_us_) < active_status_quiet_us_) {
            active_status_first_us_ = 0;
            active_status_last_us_ = 0;
            char buf[160];
            snprintf(buf, sizeof(buf),
                     "Channel %s: re-handshake on sustained client status while ACTIVE",
                     channel_name.c_str());
            MessageLog::instance()->add(buf);
            DBG_CHANNELS << buf << "\n";
            {
                FileLogger fl(program_name);
                fl.f() << buf << "\n";
            }
            setState(ChannelImplementation::UPLOADING);
        }
    }
}

void Channel::setupAllShadows() {
    if (!all) {
        return;
    }
    std::map<std::string, Channel *>::iterator iter = all->begin();
    while (iter != all->end()) {
        Channel *chn = (*iter).second;
        iter++;
        if (chn) {
            chn->setupShadows();
        }
    }
}

void Channel::setupFilters() {
    if (last_modified < last_checked) {
        return;
    }
    DBG_CHANNELS << channel_name << " setting up filters\n";
    // check if this channel monitors exports and if so, add machines that have exports
    if (definition()->monitors_exports || monitors_exports) {
        std::list<MachineInstance *>::iterator m_iter = MachineInstance::begin();
        while (m_iter != MachineInstance::end()) {
            MachineInstance *machine = *m_iter++;
            if (!machine->modbus_exports.empty()) {
                this->channel_machines.insert(machine);
                machine->publish();
            }
        }
    }

    if (definition()->monitor_linked.size()) {
        std::set<std::string>::const_iterator iter = definition()->monitor_linked.begin();
        while (iter != definition()->monitor_linked.end()) {
            const std::string &machine_name = *iter++;
            MachineInstance *master = MachineInstance::find(machine_name.c_str());
            if (!master) {
                char buf[150];
                snprintf(buf, 150, "Channel %s cannot find master machine %s", channel_name.c_str(),
                         machine_name.c_str());
                MessageLog::instance()->add(buf);
                DBG_CHANNELS << buf << "\n";
            }
            std::list<MachineInstance *>::iterator m_iter = MachineInstance::begin();
            while (m_iter != MachineInstance::end()) {
                MachineInstance *machine = *m_iter++;
                if (machine && machine->listens.count(master) &&
                    !this->channel_machines.count(machine)) {
                    machine->publish();
                    this->channel_machines.insert(machine);
                }
            }
        }
    }

    std::set<std::string>::iterator iter = definition()->monitors_patterns.begin();
    while (iter != definition()->monitors_patterns.end()) {
        const std::string &pattern = *iter++;
        rexp_info *rexp = create_pattern(pattern.c_str());
        if (!rexp->compilation_error) {
            std::list<MachineInstance *>::iterator m_iter = MachineInstance::begin();
            while (m_iter != MachineInstance::end()) {
                MachineInstance *machine = *m_iter++;
                if (machine && execute_pattern(rexp, machine->getName().c_str()) == 0) {
                    if (!this->channel_machines.count(machine)) {
                        machine->publish();
                        this->channel_machines.insert(machine);
                    }
                }
            }
        }
        else {
            MessageLog::instance()->add(rexp->compilation_error->c_str());
            DBG_CHANNELS << "Channel error: " << definition()->name << " "
                         << *rexp->compilation_error << "\n";
        }
        release_pattern(rexp);
    }
    std::map<std::string, Value>::const_iterator prop_iter =
        definition()->monitors_properties.begin();
    while (prop_iter != definition()->monitors_properties.end()) {
        const std::pair<std::string, Value> &item = *prop_iter++;
        std::list<MachineInstance *>::iterator m_iter = MachineInstance::begin();
        //DBG_CHANNELS << "setting up channel: searching for machines where " <<item.first << " == " << item.second << "\n";
        while (m_iter != MachineInstance::end()) {
            MachineInstance *machine = *m_iter++;
            if (machine && !this->channel_machines.count(machine)) {
                bool matched = false;
                // PERSISTENT == "true" selects machines that are persistent via the
                // machine-level flag OR per-field PERSISTENT OPTION markers. The
                // reserved "PERSISTENT" property is unset for per-field machines, so
                // fall back to isPersistent() which covers both.
                if (item.first == "PERSISTENT" && item.second == "true") {
                    matched = machine->isPersistent();
                }
                else {
                    const Value &val = machine->getValue(item.first);
                    // match if the machine has the property and Null was given as the match value
                    //  or if the machine has the property and it matches the provided value
                    matched = val != SymbolTable::Null &&
                              (item.second == SymbolTable::Null || val == item.second);
                }
                if (matched) {
                    //DBG_CHANNELS << "found match " << machine->getName() <<"\n";
                    this->channel_machines.insert(machine);
                    machine->publish();
                }
            }
        }
    }

    // ignore machines based on patterns in the channel definition
    definition()->processIgnoresPatternList(definition()->ignores_patterns.begin(),
                                            definition()->ignores_patterns.end(), this);

    // include machines specifically named in the channel definition
    iter = definition()->monitors_names.begin();
    while (iter != definition()->monitors_names.end()) {
        const std::string &channel_name = *iter++;
        MachineInstance *machine = MachineInstance::find(channel_name.c_str());
        if (machine && !this->channel_machines.count(machine)) {
            machine->publish();
            this->channel_machines.insert(machine);
        }
    }

    //ignore machines added to the channel instance
    definition()->processIgnoresPatternList(ignores_patterns.begin(), ignores_patterns.end(), this);

    // include machines specifically named in the channel definition
    iter = monitors_names.begin();
    while (iter != monitors_names.end()) {
        const std::string &channel_name = *iter++;
        MachineInstance *machine = MachineInstance::find(channel_name.c_str());
        if (machine && !this->channel_machines.count(machine)) {
            machine->publish();
            this->channel_machines.insert(machine);
        }
    }

    does_monitor =
        monitors_exports || definition()->monitors_exports ||
        !(definition()->monitors_names.empty() && definition()->monitors_patterns.empty() &&
          definition()->monitors_properties.empty() && definition()->ignores_patterns.empty() &&
          ignores_patterns.empty() && monitors_names.empty() && monitors_patterns.empty() &&
          monitors_properties.empty());

    does_update = !definition()->updates_names.empty();
    does_share = !definition()->shares_names.empty();
    checked();
}

void ChannelDefinition::processIgnoresPatternList(std::set<std::string>::const_iterator iter,
                                                  std::set<std::string>::const_iterator last,
                                                  Channel *chn) const {
    while (iter != last) {
        const std::string &pattern = *iter++;
        DBG_CHANNELS << "setupFilters() processing pattern " << pattern << "\n";
        rexp_info *rexp = create_pattern(pattern.c_str());
        if (!rexp->compilation_error) {
            std::list<MachineInstance *>::iterator machines = MachineInstance::begin();
            while (machines != MachineInstance::end()) {
                MachineInstance *machine = *machines++;
                if (!machine) {
                    NB_MSG << "null machine detected in machine list when processing channel IGNORES" << "\n";
                    assert(false);
                    continue;
                }
                if (execute_pattern(rexp, machine->getName().c_str()) == 0) {
                    if (chn->channel_machines.count(machine)) {
                        DBG_CHANNELS << "unpublished " << machine->getName() << "\n";
                        machine->unpublish();
                        chn->channel_machines.erase(machine);
                    }
                    else {
                        DBG_CHANNELS << "ignore pattern " << pattern << " matches "
                                     << machine->fullName() << " but it is not monitored\n";
                    }
                }
                else {
                    DBG_CHANNELS << machine->getName() << " does not match " << pattern << "\n";
                }
            }
        }
        else {
            MessageLog::instance()->add(rexp->compilation_error->c_str());
            DBG_CHANNELS << "Channel error: " << name << " " << *rexp->compilation_error << "\n";
        }
        release_pattern(rexp);
    }
}
