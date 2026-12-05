// Regression: Channel::Channel publishes the channel into Channel::all before
// setDefinition() runs, so a state, property or modbus broadcast that lands in
// that window used to call definition()->hasFeature(...) on a null
// ChannelDefinition and kill iod-elc (Channel::sendStateChange, fault address
// 0x6f8; 4C-116 core 2026-12-04).
//
// The broadcasts must skip a channel that has no definition yet. A healthy
// channel is unaffected: it always has one.
#include "gtest/gtest.h"

#include "Channel.h"
#include "ControlSystemMachine.h"
#include "Dispatcher.h"
#include "Logger.h"
#include "MachineInstance.h"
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

class ChannelNullDefinitionTest : public ::testing::Test {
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
        ProcessingThread::setProcessingThreadInstance(nullptr);
        delete processing_thread_;
        processing_thread_ = nullptr;
        delete control_system_;
        control_system_ = nullptr;
        delete Dispatcher::instance();
        MessagingInterface::setContext(nullptr);
    }

    boost::condition_variable_any dispatch_cv_;
    boost::shared_mutex dispatch_mutex_;
    SharedThreadSafeQueue<Package *> dispatch_queue_{dispatch_cv_, dispatch_mutex_};
    boost::condition_variable_any mqtt_cv_;
    boost::shared_mutex mqtt_mutex_;
    SharedThreadSafeQueue<MQTTInterface::MQTTReceivedMessage *> mqtt_queue_{mqtt_cv_, mqtt_mutex_};
    NoopHardwareActivation hardware_activation_;
    ControlSystemMachine *control_system_ = nullptr;
    ProcessingThread *processing_thread_ = nullptr;
};

TEST_F(ChannelNullDefinitionTest, StateBroadcastSkipsChannelWithoutDefinition) {
    // The constructor registers the channel in Channel::all; setDefinition has
    // not run, exactly the window a peer reconnect opens.
    Channel *chn = new Channel("NULLDEF_REGRESSION", "NULLDEFTEST");
    ASSERT_NE(nullptr, chn);
    ASSERT_EQ(nullptr, chn->definition());

    MachineInstance machine("NULLDEF_MACHINE", "MACHINE");
    Channel::sendStateChange(&machine, "State", 0);
    Channel::sendPropertyChange(&machine, "VALUE", Value(1), 0);
    Channel::sendModbusUpdate(&machine, "VALUE", Value(1));

    delete chn;
    SUCCEED();
}

} // namespace
