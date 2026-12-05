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

#pragma once

#include "IODCommand.h"
#include "MachineInstance.h"
#include "MessagingInterface.h"
#include "SocketMonitor.h"
#include "symboltable.h"
#include "value.h"
#include <boost/thread/mutex.hpp>
#include <boost/thread/recursive_mutex.hpp>
#include <functional>
#include <map>
#include <ostream>
#include <set>
#include <string>

class MachineShadowInstance;
class Channel;
class MachineInterface;
class SubscriptionManager;
class ChannelImplementation {
  public:
    ChannelImplementation();
    virtual ~ChannelImplementation();
    void addMonitor(const char *);
    void addIgnorePattern(const char *);
    void addMonitorPattern(const char *);
    void addMonitorProperty(const char *, const Value &);
    void addMonitorExports();
    void addMonitorLinkedTo(const char *);
    void removeMonitor(const char *);
    void removeIgnorePattern(const char *);
    void removeMonitorPattern(const char *);
    void removeMonitorProperty(const char *, const Value &);
    void removeMonitorExports();

    void processChannelIgnoresList();

    void modified();
    void checked();

    bool monitors() const;        // does this channel monitor anything?
    bool updates() const;         // does this channel update anything?
    bool shares_machines() const; // does this channel share anything?

    static State DISCONNECTED;
    static State WAITSTART;
    static State CONNECTING;
    static State CONNECTED;
    static State DOWNLOADING;
    static State UPLOADING;
    static State ACTIVE;

    bool monitorsLinked() const { return !monitor_linked.empty(); }
    uint64_t getAuthority() const { return authority; }
    void setAuthority(uint64_t auth) { authority = auth; }

  protected:
    std::set<std::string> monitors_patterns;
    std::set<std::string> ignores_patterns;
    std::set<std::string> monitors_names;
    std::set<std::string> monitor_linked;
    std::map<std::string, Value> monitors_properties;
    std::map<std::string, Value> updates_names;
    std::map<std::string, Value> shares_names;
    bool monitors_exports;
    uint64_t last_modified; // if the modified time > check time, a full check will be used
    uint64_t last_checked;
    uint64_t authority; // used to gain permission to change remote objects

  private:
    ChannelImplementation(const ChannelImplementation &);
    ChannelImplementation &operator=(const ChannelImplementation &);
};

class ChannelDefinition : public MachineClass, public ChannelImplementation {
  public:
    enum Feature : uint8_t {
        ReportStateChanges,
        ReportPropertyChanges,
        ReportModbusUpdates,
        ReportLocalPropertyChanges
    };

    void addFeature(Feature f);
    void removeFeature(Feature f);
    bool hasFeature(Feature f) const;

    explicit ChannelDefinition(const char *name, ChannelDefinition *parent = nullptr);
    Channel *instantiate(unsigned int port);
    static void instantiateInterfaces();
    static ChannelDefinition *find(const char *name);
    static ChannelDefinition *fromJSON(const char *json);
    char *toJSON();
    bool isPublisher() const; // channel can be shared by multiple subscribers
    void setPublisher(bool which);

    void setKey(const char *);
    void setIdent(const char *);
    void setVersion(const char *);
    void addShare(const char *nm, const char *if_nm);
    void addUpdates(const char *name, const char *interface_name);
    void addShares(const char *name, const char *interface_name);
    void addSendName(const char *);
    void addReceiveName(const char *);
    void addOptionName(const char *n, Value &v);

    void processIgnoresPatternList(std::set<std::string>::const_iterator first,
                                   std::set<std::string>::const_iterator last, Channel *chn) const;

    MachineClass *interfaceFor(const char *monitored_machine) const;

    void setThrottleTime(unsigned int t) { throttle_time = t; }
    unsigned int getThrottleTime() const { return throttle_time; }

    const std::string &getIdent() { return identifier; }
    const std::string &getKey() { return psk; }
    const std::string &getVersion() { return version; }

    Value getValue(const char *property) const;

  private:
    static std::map<std::string, ChannelDefinition *> *all;
    std::set<Feature> features;
    ChannelDefinition *parent;
    bool ignore_response;
    std::string psk; // preshared key
    std::string identifier;
    std::string version;
    std::set<std::string> send_messages;
    std::set<std::string> recv_messages;
    std::map<std::string, Value> options;
    unsigned int throttle_time;

    friend class Channel;
};

class MessageHandler {
  public:
    MessageHandler();
    virtual ~MessageHandler();
    virtual void handleMessage(const char *buf, size_t len);
    virtual bool receiveMessage(zmq::socket_t &sock) = 0;
    char *data;
    size_t data_size;
};

class MachineRecord {
  public:
    MachineInstance *machine;
    uint64_t last_sent;
    std::map<std::string, Value> properties;

    explicit MachineRecord(MachineInstance *m);

  private:
    MachineRecord(const MachineRecord &other);
    MachineRecord &operator=(const MachineRecord &other);
};

class ChannelMessage {
  public:
    int message_id;
    std::string text;
    std::string response_;
    bool done;
    ChannelMessage(int msg_id, const char *msg) : message_id(msg_id), text(msg), done(false) {}
    std::string &response() { return response_; }
    void setResponse(const char *res) {
        response_ = res;
        done = true;
    }
};

class CommandSocketInfo {
  public:
    std::string address;
    zmq::socket_t *sock;
    unsigned int index;
    static unsigned int lastIndex() { return last_idx; }
    explicit CommandSocketInfo(Channel *chn);
    ~CommandSocketInfo();
    const std::string &commandSocketName() { return cmd_socket_name; }

  protected:
    std::string cmd_socket_name;
    static unsigned int last_idx;
    static boost::mutex mutex;
};

class ChannelInternals;
class IODCommand;
class Channel : public MachineInstance, public ChannelImplementation {
  public:
    Channel(const std::string &name, const std::string &type);
    ~Channel() override;
    Channel(const Channel &orig) = delete;
    Channel &operator=(const Channel &other);
    std::ostream &operator<<(std::ostream &out) const override;
    bool operator==(const Channel &other);

    void operator()();
    void abort();

    Action::Status setState(const State &new_state, uint64_t authority, bool resume) override;
    Action::Status setState(const char *new_state, uint64_t authority, bool resume) override;
    Action::Status setState(const State &new_state) override {
        return setState(new_state, 0, false);
    }
    Action::Status setState(const char *new_state) override {
        return setState(new_state, 0, false);
    }

    void idle() override;

    static void initialiseChannels();

    bool doesMonitor(); // is this channel monitoring any machines?
    bool doesUpdate();  // does this channel update any machines?
    bool doesShare();   // does this channel share any machines?
    const ChannelDefinition *definition() const { return definition_; }
    void setDefinition(const ChannelDefinition *);
    void requestStateChange(MachineInstance *machine, std::string new_state, uint64_t authority);

    const std::string &getName() const override { return channel_name; }
    const std::set<MachineInstance *> &channelMachines() const { return channel_machines; }
    size_t pendingThrottledCount() const { return throttled_items.size(); }

    static std::map<std::string, Channel *> *channels() { return all; }
    static Channel *create(unsigned int port, ChannelDefinition *defn);
    static Channel *find(const std::string &name);
    static void remove(const std::string &name);
    static int uniquePort(unsigned int range_start = 7600, unsigned int range_end = 7799);
    static bool isLocalOrPrivate(const MachineInstance *machine, const Value &key);
    static void sendPropertyChange(MachineInstance *machine, const Value &key, const Value &val,
                                   uint64_t authority = 0);
    static void sendStateChange(MachineInstance *machine, std::string new_state,
                                uint64_t authority);
    static void sendModbusUpdate(MachineInstance *machine, const std::string &property_name,
                                 const Value &new_value);
    static void sendCommand(MachineInstance *machine, std::string cmd, std::list<Value> *params,
                            MessageHeader mh);
    static void setupAllShadows();
    static Channel *findByType(const std::string &kind);
    MessagingInterface *getPublisher() { return mif; }

    void setupFilters();
    void setupShadows();
    static void setupCommandSockets();
    bool hasCommandSocket() const;
    const std::string &commandSocketAddress() const;
    CommandSocketInfo *commandSocketInfo() const;
    void enableShadows();
    void disableShadows();
    // Staged remote values are applied together on entry to ACTIVE.
    // Leaving ACTIVE restores each shadow to its defaults. Owners are untouched.
    void applyStagedShadows();
    void revertShadowsToDefaults();
    // Periodic liveness check: while ACTIVE, re-enable any owned shadow that has
    // been left disabled (a transition that enables them may never run again).
    // Throttled internally; safe to call from the housekeeping loop.
    void reconcileShadows();
    // Re-send this channel's own state/property picture while ACTIVE, whether or
    // not anything changed locally. A mirror is reconciled on exactly two
    // occasions (channel ACTIVE, and a live change at the owner), so an owner
    // that holds its value for days leaves a mirror that missed the handshake
    // stale forever. Re-asserting is silent at the receiving end (setState is a
    // no-op on an identical state, setValue reports "already the same"), so the
    // cost is a few hundred bytes per period and no sampler rows.
    // Throttled internally: safe to call every housekeeping pass.
    void assertShadowStates();
    // Is a fresh picture due at `now`? Exposed so the throttle can be tested.
    bool shadowResyncDue(uint64_t now) const;
    uint64_t shadowResyncPeriodUs() const;
    void forEachOwnedShadow(const std::function<void(MachineShadowInstance *, uint64_t)> &op);
    void startServer(
        ProtocolType proto = eZMQ); // used by shared (publish/subscribe) and one-to-one channels
    void startClient();             // used by shared (publish/subscribe) channels
    void startSubscriber();
    void stopSubscriber();
    void stopServer();
    bool isClient(); // does this channel connect to another instance of clockwork?
    bool syncRemoteStates(std::list<std::string> &);
    void syncInterfaceProperties(MachineInstance *m, std::list<std::string> &);
    zmq::socket_t *createCommandSocket(bool client_endpoint);

    void addSocket(int route_id, const char *addr);

    void start(); // begin executing by making connections or serving
    void stop();
    bool started();
    void enable() override; // enable messages to pass through the channel
    void disable() override;
    void checkStateChange(std::string event); // change state after receiving a done from current state
    static void abort_all();

    bool matches(MachineInstance *machine, const std::string &name);
    bool patternMatches(const std::string &machine_name);
    bool filtersAllow(MachineInstance *machine);

    void setPort(unsigned int new_port);
    unsigned int getPort() const;

    void setThrottleTime(unsigned int t) { throttle_time = t; }

    // poll channels and return number of descriptors with activity
    static void startChannels();
    static void stopChannels();
    //static int pollChannels(zmq::pollitem_t * &poll_items, long timeout, int n = 0);
    static void handleChannels();
    //void setMessageHandler(MessageHandler *handler)  { message_handler = handler; }
    zmq::pollitem_t *getPollItems();
    bool sendMessage(const char *msg, zmq::socket_t &sock, std::string &response,
                     MessageHeader &header);
    void sendMessage(const char *msg, zmq::socket_t &sock);

    static void sendPropertyChanges(MachineInstance *machine);
    typedef std::map<std::string, Value> PropertyRecords;

    void addConnection();
    void dropConnection();

    // Client handshake: send/retry "status" while stuck in DOWNLOADING.
    // Server handshake: latch early "status" until WAITSTART can consume it.
    void sendClientHandshakeStatus(const char *reason);
    void maybeRetryClientHandshakeStatus();
    bool shouldIgnoreWaitStart(const State &prior) const;

    void sendPropertyChangeMessage(MachineInstance *m, const std::string &name, const Value &key,
                                   const Value &val, uint64_t authority = 0);
    /*
        void newPendingCommand(IODCommand *cmd);
        IODCommand *getCommand();
        void putCompletedCommand(IODCommand *cmd);
        IODCommand *getCompletedCommand();
    */

  private:
    std::string channel_name;

  protected:
    ChannelInternals *internals;

    std::map<MachineInstance *, MachineRecord *> throttled_items;

    void checkCommunications();
    void setPollItemBase(zmq::pollitem_t *);

    bool throttledItemsReady(uint64_t now_usecs) const;
    void sendThrottledUpdates();

    unsigned int port;
    const ChannelDefinition *definition_;
    std::string identifier;
    std::string version;
    MessagingInterface *mif;
    static std::map<std::string, Channel *> *all;
    std::set<MachineInstance *> channel_machines;
    SubscriptionManager *communications_manager;
    //zmq::pollitem_t *poll_items;
    MessageHandler *message_handler;
    SocketMonitor *monit_subs;
    SocketMonitor *monit_pubs;
    EventResponder *connect_responder;
    EventResponder *disconnect_responder;

    unsigned int throttle_time;
    static boost::mutex update_mutex;
    static boost::mutex command_socket_mutex;

    int connections;
    bool aborted;
    bool started_;
    zmq::socket_t *cmd_client;
    zmq::socket_t *cmd_server;
    SequenceNumber seqno;
    uint64_t last_throttled_send;

    // these are cached values updated by setupFilters() each time the channel changes
    bool does_monitor;
    bool does_share;
    bool does_update;

    // Handshake recovery (see CW2CW WAITSTART/DOWNLOADING hang)
    // Client: last time "status" was sent; 0 means never/not in handshake.
    uint64_t last_client_status_send_us_;
    // Server: "status" arrived before WAITSTART (or was otherwise not applied yet).
    bool pending_client_status_;
    // Server: span of client "status" while ACTIVE. 0 means no latch.
    // A gap of active_status_quiet_us_ drops the latch. Status that continues
    // for active_status_sustain_us_ starts one UPLOADING.
    uint64_t active_status_first_us_;
    uint64_t active_status_last_us_;
    // Resend interval while client remains in DOWNLOADING (microseconds).
    static const uint64_t client_status_retry_us_ = 500000; // 500 ms
    static const uint64_t active_status_sustain_us_ = 2000000; // 2 s
    static const uint64_t active_status_quiet_us_ = 1000000;   // 1 s
    // How often a live channel re-checks that its mirrors are enabled. Cheap
    // (an enabled() test per owned mirror), but not free, so it is periodic.
    uint64_t last_shadow_reconcile_us_;
    static const uint64_t shadow_reconcile_interval_us_ = 5000000; // 5 s
    // Periodic re-assert of this channel's own picture (see assertShadowStates).
    uint64_t last_shadow_assert_us_;
    // One report per handshake, not one per housekeeping pass.
    bool shadow_untaught_reported_;
    static const uint64_t shadow_resync_default_us_ = 30000000; // 30 s

    friend class SyncRemoteStatesAction;
    friend class ChannelDefinition;
};

std::ostream &operator<<(std::ostream &out, const Channel &m);
