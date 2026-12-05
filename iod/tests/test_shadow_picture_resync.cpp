// Regression: a mirror that misses the handshake picture has to be repaired
// while the channel is still ACTIVE, and it has to be reported.
//
// A mirror is taught on exactly two occasions: the channel entering ACTIVE
// (applying the picture staged during the handshake) and a live state or
// property change at the owner. An owner that holds its value - a block flag
// that stays off, a guard that stays true - never changes, so a mirror that
// missed the handshake picture keeps its machine INITIAL state indefinitely
// while the channel reports ACTIVE and the link reports ok. Nothing re-asserts
// the owner's current value, and nothing says the mirror was never taught.
//
// The repair is to re-send the owner's own picture on a slow cadence. It stays
// silent at the receiving end because an identical state is a no-op and an
// identical property value is "already the same", so the fleet's sampler does
// not see the refresh.
#include "gtest/gtest.h"

#include "Channel.h"
#include "ControlSystemMachine.h"
#include "Dispatcher.h"
#include "Logger.h"
#include "MachineInstance.h"
#include "MachineShadowInstance.h"
#include "MessageLog.h"
#include "MessagingInterface.h"
#include "ProcessingThread.h"

#include "library_globals.cpp"

#include <cstdlib>
#include <string>

namespace {

class NoopHardwareActivation : public HardwareActivation {
  public:
    bool initialiseHardware() override { return true; }
};

std::string messageLog() {
    char *messages = MessageLog::instance()->toString(MessageLog::instance()->count());
    std::string result(messages ? messages : "");
    free(messages);
    return result;
}

int countOccurrences(const std::string &haystack, const std::string &needle) {
    int n = 0;
    for (std::string::size_type p = haystack.find(needle); p != std::string::npos;
         p = haystack.find(needle, p + needle.size())) {
        ++n;
    }
    return n;
}

class ShadowPictureResyncTest : public ::testing::Test {
  protected:
    void SetUp() override {
        MessagingInterface::setContext(new zmq::context_t);
        Logger::instance();
        MessageLog::setMaxMemory(10000);
        Dispatcher::create(dispatch_queue_);
        control_system_ = new ControlSystemMachine;
        processing_thread_ = &ProcessingThread::create(
            control_system_, hardware_activation_, *IODCommandThread::instance(), dispatch_queue_,
            mqtt_queue_);
    }

    void TearDown() override {
        delete channel_;
        channel_ = nullptr;
        delete def_;
        def_ = nullptr;
        ProcessingThread::setProcessingThreadInstance(nullptr);
        delete processing_thread_;
        processing_thread_ = nullptr;
        delete control_system_;
        control_system_ = nullptr;
        delete Dispatcher::instance();
        MessagingInterface::setContext(nullptr);
    }

    // A mirror is enabled by an action queued on the channel, so the channel has
    // to be given a chance to run it.
    void drainChannel() {
        for (int i = 0; i < 200 && channel_->executingCommand(); ++i) {
            channel_->idle();
        }
    }

    // Names are process-global registries, so every fixture needs its own.
    static std::string uniqueSuffix() {
        static int n = 0;
        return std::to_string(++n);
    }

    // One mirror machine standing in for an object owned by the peer.
    void makeMirrorChannel() {
        const std::string suffix = uniqueSuffix();
        mirror_name_ = "M_TestResyncMirror_" + suffix;
        def_name_ = "test_resync_channel_" + suffix;

        iface_class_ = new MachineClass("TESTRESYNCINTERFACE");

        mirror_ = MachineInstanceFactory::create(mirror_name_.c_str(), "TESTRESYNCINTERFACE",
                                                 MachineInstance::MACHINE_SHADOW);
        ASSERT_NE(nullptr, mirror_);
        mirror_->setStateMachine(iface_class_);
        // The parser registers machines in the global table; the factory does
        // not, and a lookup by name reads that table.
        machines[mirror_name_] = mirror_;

        def_ = new ChannelDefinition(def_name_.c_str());
        def_->addUpdates(mirror_name_.c_str(), "TESTRESYNCINTERFACE");

        channel_ = Channel::create(7791, def_);
        ASSERT_NE(nullptr, channel_);
        ASSERT_EQ(def_, channel_->definition());

        channel_->enable();
    }

    // Bring the channel to ACTIVE the way a completed handshake does.
    void activate() {
        channel_->addConnection();
        drainChannel();
        channel_->setState(ChannelImplementation::ACTIVE);
        drainChannel();
        ASSERT_TRUE(channel_->getCurrent() == ChannelImplementation::ACTIVE);
        ASSERT_TRUE(mirror_->enabled());
    }

    MachineShadowInstance *shadow() { return dynamic_cast<MachineShadowInstance *>(mirror_); }

    boost::condition_variable_any dispatch_cv_;
    boost::shared_mutex dispatch_mutex_;
    SharedThreadSafeQueue<Package *> dispatch_queue_{dispatch_cv_, dispatch_mutex_};
    boost::condition_variable_any mqtt_cv_;
    boost::shared_mutex mqtt_mutex_;
    SharedThreadSafeQueue<MQTTInterface::MQTTReceivedMessage *> mqtt_queue_{mqtt_cv_, mqtt_mutex_};
    NoopHardwareActivation hardware_activation_;
    ControlSystemMachine *control_system_ = nullptr;
    ProcessingThread *processing_thread_ = nullptr;

    MachineClass *iface_class_ = nullptr;
    MachineInstance *mirror_ = nullptr;
    std::string mirror_name_;
    std::string def_name_;
    ChannelDefinition *def_ = nullptr;
    Channel *channel_ = nullptr;
};

// A mirror that has received nothing while the channel is ACTIVE is not merely
// at its fail-safe default: it never got a picture at all. Say so, by name.
TEST_F(ShadowPictureResyncTest, UntaughtMirrorIsReportedWhileTheChannelIsActive) {
    makeMirrorChannel();
    activate();
    ASSERT_NE(nullptr, shadow());
    ASSERT_FALSE(shadow()->everTaught()) << "nothing has been delivered to this mirror";

    MessageLog::instance()->purge();
    channel_->reconcileShadows();
    const std::string log = messageLog();

    EXPECT_NE(std::string::npos, log.find("never received a state from the peer")) << log;
    EXPECT_NE(std::string::npos, log.find(mirror_name_))
        << "the report must name the mirror: " << log;
}

// The report is per handshake, not per housekeeping pass: a stale mirror must be
// visible, but it must not flood the log the box keeps for its own forensics.
TEST_F(ShadowPictureResyncTest, UntaughtMirrorIsReportedOncePerHandshake) {
    makeMirrorChannel();
    activate();

    MessageLog::instance()->purge();
    channel_->reconcileShadows();
    channel_->reconcileShadows();
    channel_->reconcileShadows();

    EXPECT_EQ(1, countOccurrences(messageLog(), "never received a state from the peer"));
}

// A mirror that has been taught is not a fault, even if its channel re-handshakes
// later: only a mirror that has never received anything is reported.
TEST_F(ShadowPictureResyncTest, TaughtMirrorIsNotReported) {
    makeMirrorChannel();
    activate();
    ASSERT_NE(nullptr, shadow());
    shadow()->markTaught();
    ASSERT_TRUE(shadow()->everTaught());

    MessageLog::instance()->purge();
    channel_->reconcileShadows();

    EXPECT_EQ(0, countOccurrences(messageLog(), "never received a state from the peer"));
}

// Entering ACTIVE must schedule a picture immediately: that is the moment a
// missed handshake picture is repaired, rather than one whole period later.
TEST_F(ShadowPictureResyncTest, PictureIsDueOnEntryToActiveAndThenThrottled) {
    makeMirrorChannel();
    activate();

    EXPECT_TRUE(channel_->shadowResyncDue(nowMicrosecs()))
        << "entering ACTIVE must leave a picture due on the next housekeeping pass";

    channel_->assertShadowStates();

    EXPECT_FALSE(channel_->shadowResyncDue(nowMicrosecs()))
        << "the picture is throttled: one per period, not one per pass";
}

// The resync period is per channel, so a link can be tuned or have the refresh
// turned off without a rebuild. 0 disables it.
TEST_F(ShadowPictureResyncTest, ShadowResyncPeriodComesFromTheChannelOption) {
    makeMirrorChannel();

    EXPECT_EQ(30000000ull, channel_->shadowResyncPeriodUs()) << "default is 30 s";

    // The parser stores OPTION values in the channel definition; do the same.
    Value five(5);
    def_->addOptionName("shadow_resync", five);
    EXPECT_EQ(5000000ull, channel_->shadowResyncPeriodUs()) << "OPTION shadow_resync 5";

    Value zero(0);
    def_->addOptionName("shadow_resync", zero);
    EXPECT_EQ(0ull, channel_->shadowResyncPeriodUs()) << "0 disables the refresh";
}

// With the refresh disabled the channel must not send a picture at all, so an
// operator can turn it off on a link where even the silent refresh is unwanted.
TEST_F(ShadowPictureResyncTest, ZeroPeriodDisablesTheRefresh) {
    makeMirrorChannel();
    activate();
    Value zero(0);
    def_->addOptionName("shadow_resync", zero);

    EXPECT_FALSE(channel_->shadowResyncDue(nowMicrosecs()));
    channel_->assertShadowStates();
    EXPECT_EQ(nullptr, channel_->executingCommand())
        << "a disabled refresh must not queue a sync action";
}

} // namespace
