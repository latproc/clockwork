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

#include <fstream>
#include <inttypes.h>
#include <iostream>
#include <list>
#include <sstream>
#include <stdlib.h>
#include <string>
#include <sys/param.h>
#include <vector>
#include <unistd.h>

#include <boost/filesystem.hpp>
#include <boost/thread/condition.hpp>
#include <boost/thread/mutex.hpp>
#include <boost/utility.hpp>
#include <sys/stat.h>
#ifdef __APPLE__
#include <sys/dir.h>
#endif

#include "Channel.h"
#include "Configuration.h"
#include "DebugExtra.h"
#include "Logger.h"
#include "MachineCommandAction.h"
#include "MachineInstance.h"
#include "RecordClass.h"
#include "Message.h"
#include "MessageLog.h"
#include "ModbusInterface.h"
#include "PersistentStore.h"
#include "clockwork.h"
#include "options.h"
#include "symboltable.h"
#include "MachineClass.h"
#include "cwlang.h"

#ifndef EC_SIMULATOR
#include "ECInterface.h"
#ifdef USE_SDO
#include "SDOEntry.h"
#endif //USE_SDO
#endif

#ifdef CW_DEBUG_LIST_REENTRY
#include <ThreadSafeList.h>
thread_local std::vector<const void*> ThreadSafeListReentryProbe::stack;
#endif

extern int yylineno;
extern int yycharno;
const char *yyfilename = 0;
extern FILE *yyin;
int yyparse();
int yylex(void);
SymbolTable globals;
static bool cw_framework_initialised = false;

std::list<std::string> error_messages;
int num_errors = 0;

ClockworkInterpreter *ClockworkInterpreter::_instance = 0;
MachineInstance *_settings = 0;

void ClockworkProcessManager::SetTime(uint64_t t) {
    ClockworkInterpreter *cw = ClockworkInterpreter::instance();
    if (t >= cw->now()) {
        cw->current_time = t;
    }
}

ClockworkInterpreter::ClockworkInterpreter() : cycle_delay(0), default_poll_delay(0) {
    current_time = microsecs();
}

ClockworkInterpreter *ClockworkInterpreter::instance() {
    if (!_instance) {
        _instance = new ClockworkInterpreter;
    }
    return _instance;
}

void ClockworkInterpreter::setup(MachineInstance *new_settings) {
    _settings = new_settings;
    cycle_delay = &ClockworkInterpreter::instance()->settings()->getValue("CYCLE_DELAY");
    default_poll_delay =
        ClockworkInterpreter::instance()->settings()->getMutableValue("POLLING_DELAY");

    MachineInstance::polling_delay = default_poll_delay;
}

MachineInstance *ClockworkInterpreter::settings() { return _settings; }

static const char *tool_basename(const char *argv0) {
    if (!argv0 || !argv0[0]) {
        return "clockwork";
    }
    const char *slash = strrchr(argv0, '/');
    return slash ? slash + 1 : argv0;
}

static bool tool_is_cw(const char *argv0) {
    return strcmp(tool_basename(argv0), "cw") == 0;
}

void usage(int argc, char const *argv[]) {
    const char *name = tool_basename(argv[0]);
    const bool cw = tool_is_cw(argv[0]);

    std::cerr << "Usage: " << name << " [options] <source-dir-or-file>...\n\n";
    if (cw) {
        std::cerr << "Clockwork simulator. Parses the same LPC as plant iod but does not\n"
                     "talk to EtherCAT. MQTT is off unless you pass --mqtt.\n\n";
    }
    else {
        std::cerr << "Plant Clockwork runtime (iod / iod-elc). MQTT starts automatically\n"
                     "when an MQTTBROKER instance is defined in the loaded LPC.\n\n";
    }

    std::cerr
        << "General:\n"
        << "  -h, --help                 Show this help and exit\n"
        << "  -v                         Verbose logging\n"
        << "  -t                         Parse and semantic-check, write modbus map, then exit\n"
        << "  --parse-only               Parse and semantic-check, then exit (no runtime)\n"
        << "  -l FILE                    Log file (use - for stdout)\n"
        << "  -i FILE                    Persistent store\n"
        << "  -c FILE                    Debug flag file (iod.conf)\n"
        << "  --name NAME                Process name (default CLOCKWORK)\n"
        << "  --stats / --nostats        Enable or disable statistics\n"
        << "  --export_c                 Generate C export and exit\n"
        << "  --config FILE              Thread CPU / RT priority file\n"
        << "\n"
        << "MQTT:\n";
    if (cw) {
        std::cerr
            << "  --mqtt, --enable-mqtt      Connect MQTTBROKER (off by default).\n"
            << "                             Do not use this on a laptop sim against a\n"
            << "                             plant broker; it will steal the plant client.\n"
            << "                             Omit this flag for normal simulation.\n";
    }
    else {
        std::cerr
            << "  MQTT connects automatically when LPC defines MQTTBROKER.\n"
            << "  --mqtt, --enable-mqtt      Accepted for compatibility; not required.\n"
            << "                             Plant iod-elc always starts MQTT.\n";
    }

    std::cerr
        << "\n"
        << "Ports and mappings:\n"
        << "  -cp PORT                   Command / iosh port (default 5555)\n"
        << "  -p PORT                    Publisher port\n"
        << "  -ps PORT                   Persistent-store port\n"
        << "  -mp PORT                   Modbus port\n"
        << "  -m FILE                    Modbus mapping file\n"
        << "  -g FILE                    Write dependency graph to FILE\n"
        << "  -r NAME                    Dependency graph root\n"
        << "\n"
        << "EtherCAT / setup (iod-elc; ignored or unused on cw):\n"
        << "  -e IFACE                   EtherCAT adapter name\n"
        << "  --setup-recipe FILE, -R    Ordered setup recipe (repeatable; FILE@pos)\n"
        << "  --setup-positions LIST     Positions for the last --setup-recipe\n"
        << "  --setup-domain ID          Domain for the last --setup-recipe\n"
        << "  --setup-product CODE       Product code for the last --setup-recipe\n"
        << "  --setup-vendor ID          Vendor id for the last --setup-recipe\n"
        << "\n"
        << "Sources after options are LPC files or directories (scanned).\n";
}

static void listDirectory(const std::string pathToCheck, std::list<std::string> &file_list) {
    boost::filesystem::path dir(pathToCheck.c_str());
    try {
        for (boost::filesystem::directory_iterator iter =
                 boost::filesystem::directory_iterator(dir);
             iter != boost::filesystem::directory_iterator(); iter++) {
            boost::filesystem::directory_entry file = *iter;
            char *path_str = strdup(file.path().native().c_str());
            struct stat file_stat;
            int err = stat(path_str, &file_stat);
            if (err == -1) {
                std::cerr << "Error: " << strerror(errno) << " checking file type for " << path_str
                          << "\n";
            }
            else if (file_stat.st_mode & S_IFDIR) {
                listDirectory(path_str, file_list);
            }
            else if (boost::filesystem::exists(file.path()) &&
                     (file.path().extension() == ".lpc" || file.path().extension() == ".cw")) {
                file_list.push_back(file.path().native());
            }
            free(path_str);
        }
    }
    catch (const boost::filesystem::filesystem_error &ex) {
        std::cerr << ex.what() << '\n';
    }
}

int load_preset_modbus_mappings() {
    // load preset modbus mappings
    std::ifstream modbus_mappings_file(modbus_map());
    if (!modbus_mappings_file) {
        DBG_INITIALISATION << "No preset modbus mapping file found\n";
    }
    else {
        char buf[200];
        int lineno = 0;
        int errors = 0;

        int max_disc = 0;
        int max_coil = 0;
        int max_input = 0;
        int max_holding = 0;
        bool generate_length = false; // backward compatibility for old mappings files
        while (modbus_mappings_file.getline(buf, 200, '\n')) {
            ++lineno;
            std::stringstream line(buf);
            std::string group_addr, group, addr, name, type;
            int length = 1;
            line >> group_addr;
            size_t pos = group_addr.find(':');
            if (pos != std::string::npos) {
                group = group_addr;
                line >> name >> type;
                if (!(line >> length)) {
                    generate_length = true;
                }
                group.erase(pos);
                addr = group_addr;
                addr = group_addr.substr(pos + 1);
                std::string lookup_name(name);
                if (group == "0") {
                    size_t pos = lookup_name.rfind("cmd_");
                    if (pos != std::string::npos) {
                        lookup_name = lookup_name.replace(pos, 4, "");
                        name = lookup_name;
                    }
                }
                if (ModbusAddress::preset_modbus_mapping.count(lookup_name) == 0) {
                    int group_num, addr_num;
                    char *end = 0;
                    group_num = (int)strtol(group.c_str(), &end, 10);
                    if (*end) {
                        std::cerr << "error loading modbus mappings from " << modbus_map()
                                  << " at line " << lineno << " " << *end << "not expected\n";
                        ++errors;
                        continue;
                    }
                    addr_num = (int)strtol(addr.c_str(), &end, 10);
                    if (*end) {
                        std::cerr << "error loading modbus mappings from " << modbus_map()
                                  << " at line " << lineno << " " << *end << "not expected\n";
                        ++errors;
                        continue;
                    }
                    if (generate_length) {
                        if (type == "Signed_int_32") {
                            length = 2;
                        }
                        else if (type == "Floating_PT_32") {
                            length = 1;
                        }
                    }
                    if (group_num == 0) {
                        if (addr_num >= max_coil) {
                            max_coil = addr_num + 1;
                        }
                    }
                    else if (group_num == 1) {
                        if (addr_num >= max_disc) {
                            max_disc = addr_num + 1;
                        }
                    }
                    else if (group_num == 3) {
                        if (addr_num >= max_input) {
                            max_input = addr_num + 1;
                        }
                    }
                    else if (group_num == 4) {
                        if (addr_num >= max_holding) {
                            max_holding = addr_num + 1;
                        }
                    }
                    ModbusExport::Type exportType(ModbusExport::discrete);
                    if (type == "Signed_int_16") {
                        if (group_num == 3) {
                            exportType = ModbusExport::reg;
                        }
                        else {
                            exportType = ModbusExport::rw_reg;
                        }
                    }
                    if (type == "Signed_int_32") {
                        if (group_num == 3) {
                            exportType = ModbusExport::reg32;
                        }
                        else {
                            exportType = ModbusExport::rw_reg32;
                        }
                    }
                    if (type == "Floating_PT_32") {
                        exportType = ModbusExport::float32;
                    }
                    DBG_MODBUS << "Loaded modbus mapping " << group_num << " " << addr << " "
                               << length << "\n";
                    ModbusAddressDetails details(group_num, addr_num, exportType, length);
                    ModbusAddress::preset_modbus_mapping[name] = details;
                }
            }
            else {
                std::cerr << "error loading modbus mappings from " << modbus_map() << " at line "
                          << lineno << " missing ':' in " << group_addr << "\n";
                ++errors;
            }
        }
        if (errors) {
            std::cerr << errors << " errors. aborting.\n";
            return 1;
        }
        if (max_disc >= ModbusAddress::nextDiscrete()) {
            ModbusAddress::setNextDiscrete(max_disc + 1);
        }
        if (max_coil >= ModbusAddress::nextCoil()) {
            ModbusAddress::setNextCoil(max_coil + 1);
        }
        if (max_input >= ModbusAddress::nextInputRegister()) {
            ModbusAddress::setNextInputRegister(max_input + 1);
        }
        if (max_holding >= ModbusAddress::nextHoldingRegister()) {
            ModbusAddress::setNextHoldingRegister(max_holding + 1);
        }
    }
    return 0; // no error
}

MachineClass *makeSettingsClass(const char *host_name) {
    MachineClass *result = new MachineClass("SYSTEMSETTINGS");
    result->addState("ready");
    result->default_state = State("ready");
    result->initial_state = State("ready");
    result->disableAutomaticStateChanges();
    result->setProperty("INFO", "Clockwork host");
    result->setProperty("HOST", host_name);
    result->setProperty("VERSION", "0.9");
    // CYCLE_DELAY  = EtherCAT bus period (µs), applied at activate and frozen for the run.
    // POLLING_DELAY = Clockwork process-data pull period (µs); adjustable any time.
    // Bus 500 µs (2 kHz); CW pull 2000 µs so process load stays near legacy.
    result->setProperty("CYCLE_DELAY", 500);
    result->setProperty("POLLING_DELAY", 2000);
    return result;
}

MachineClass *makeClockworkClass() {
    MachineClass *result = new MachineClass("CLOCKWORK");
    result->addState("ready");
    result->default_state = State("ready");
    result->initial_state = State("ready");
    result->disableAutomaticStateChanges();
    result->setProperty("PROTOCOL", "CLOCKWORK");
    result->setProperty("HOST", "localhost");
    result->setProperty("PORT", 5600);
    return result;
}

MachineClass *makePointMachineClass() {
    auto result = new MachineClass("POINT");
    result->parameters.push_back(Parameter("module"));
    result->parameters.push_back(Parameter("offset"));
    result->addState("on", true);
    result->addState("off", true);
    result->default_state = State("off");
    result->initial_state = State("off");
    result->disableAutomaticStateChanges();
    // Sample timestamp from EtherCAT process-image reads (updated without VALUE events).
    result->setProperty("IOTIME", Value(0));
    return result;
}

MachineClass *makeStatusFlagMachineClass() {
    auto result = new MachineClass("STATUS_FLAG");
    result->parameters.push_back(Parameter("module"));
    result->parameters.push_back(Parameter("offset"));
    result->parameters.push_back(Parameter("entry"));
    result->addState("on");
    result->addState("off");
    result->default_state = State("off");
    result->initial_state = State("off");
    result->disableAutomaticStateChanges();
    result->setProperty("IOTIME", Value(0));
    return result;
}

MachineClass *makeAnalogueInMachineClass() {
    MachineClass *result = new MachineClass("ANALOGINPUT");
    result->parameters.push_back(Parameter("module"));
    result->parameters.push_back(Parameter("offset"));
    result->parameters.push_back(Parameter("filter_settings"));
    result->addState("stable");
    result->addState("unstable");
    result->default_state = State("stable");
    result->initial_state = State("stable");
    result->disableAutomaticStateChanges();
    result->setProperty("IOTIME", Value(0));
    result->setProperty("VALUE", Value(0));
    result->setProperty("Position", Value(0));
    result->setProperty("Velocity", Value(0.0));
    result->setProperty("Acceleration", Value(0.0));
    // Engineering scale (same role as CLOCKEDANALOGINPUT factor/base/window).
    result->setProperty("factor", Value(1.0));
    result->setProperty("base", Value(0.0));
    result->setProperty("window", Value(0.0));
    return result;
}

MachineClass *makeDigitalValueMachineClass() {
    auto result = new MachineClass("DIGITALVALUE");
    result->parameters.push_back(Parameter("module"));
    result->parameters.push_back(Parameter("offset"));
    result->addState("idle");
    result->addState("stable");
    result->addState("unstable");
    result->default_state = State("idle");
    result->initial_state = State("idle");
    result->disableAutomaticStateChanges();
    result->setProperty("IOTIME", Value(0));
    result->setProperty("VALUE", Value(0));
    // Optional MASK: non-zero selects bits from the packed PDO word into VALUE.
    // Named status flags are Clockwork concerns, not iod.
    result->setProperty("MASK", Value(0));
    return result;
}

MachineClass *makeCounterMachineClass() {
    MachineClass *result = new MachineClass("COUNTER");
    result->parameters.push_back(Parameter("module"));
    result->parameters.push_back(Parameter("offset"));
    result->addState("stable");
    result->addState("unstable");
    result->addState("off");
    result->default_state = State("off");
    result->initial_state = State("off");
    result->disableAutomaticStateChanges();
    result->setProperty("IOTIME", Value(0));
    result->setProperty("VALUE", Value(0));
    result->setProperty("Position", Value(0));
    result->setProperty("Velocity", Value(0));
    // Engineering scale (CLOCKEDCOUTER* factor/base/window).
    result->setProperty("factor", Value(1.0));
    result->setProperty("base", Value(0.0));
    result->setProperty("window", Value(0.0));
    return result;
}

MachineClass *makeRateEstimatorMachineClass() {
    MachineClass *result = new MachineClass("RATEESTIMATOR");
    result->parameters.push_back(Parameter("position_input"));
    result->parameters.push_back(Parameter("settings"));
    result->addState("stable");
    result->addState("unstable");
    result->addState("off");
    result->default_state = State("off");
    result->initial_state = State("off");
    result->disableAutomaticStateChanges();
    result->setProperty("VALUE", Value(0));
    result->setProperty("position", Value(0));
    return result;
}

MachineClass *makeCounterRateMachineClass() {
    MachineClass *result = new MachineClass("COUNTERRATE");
    result->parameters.push_back(Parameter("position_output"));
    result->parameters.push_back(Parameter("module"));
    result->parameters.push_back(Parameter("offset"));
    result->addState("stable");
    result->addState("unstable");
    result->addState("off");
    result->default_state = State("off");
    result->initial_state = State("off");
    result->disableAutomaticStateChanges();
    result->setProperty("VALUE", Value(0));
    result->setProperty("position", Value(0));
    return result;
}

MachineClass *makeAnalogueOutputMachineClass() {
    MachineClass *result = new MachineClass("ANALOGOUTPUT");
    result->parameters.push_back(Parameter("module"));
    result->parameters.push_back(Parameter("offset"));
    result->addState("stable");
    result->addState("unstable");
    result->default_state = State("stable");
    result->initial_state = State("stable");
    result->setProperty("VALUE", Value(0));
    return result;
}

MachineClass *makeListMachineClass() {
    MachineClass *result = new MachineClass("LIST");
    result->addState("empty");
    result->addState("nonempty");
    result->default_state = State("empty");
    result->initial_state = State("empty");
    result->setProperty("VALUE", Value(0));
    return result;
}

MachineClass *makeSpeedControllerMachineClass() {
    MachineClass *result = new MachineClass("SPEEDCONTROLLER");
    result->parameters.push_back(Parameter("module"));
    result->parameters.push_back(Parameter("offset"));
    result->parameters.push_back(Parameter("settings"));
    result->parameters.push_back(Parameter("position"));
    result->parameters.push_back(Parameter("speed"));
    result->addState("stable");
    result->addState("unstable");
    result->default_state = State("stable");
    result->initial_state = State("stable");
    result->setProperty("VALUE", Value(0));
    return result;
}

MachineClass *makeReferenceMachineClass() {
    MachineClass *result = new MachineClass("REFERENCE");
    result->addState("ASSIGNED");
    result->addState("EMPTY");
    result->default_state = State("EMPTY");
    result->initial_state = State("EMPTY");
    return result;
}

MachineClass *makeModuleMachineClass() {
    MachineClass *result = new MachineClass("MODULE");
    result->disableAutomaticStateChanges();
    result->addState("PREOP");
    result->addState("BOOT");
    result->addState("SAFEOP");
    result->addState("OP");
    result->addState("ERROR");
#ifdef EC_SIMULATOR
    result->transitions.push_back(Transition(State("INIT"), State("OP"), Message("turnOn")));
    result->transitions.push_back(Transition(State("INIT"), State("PREOP"), Message("powerUp")));
    result->transitions.push_back(Transition(State("PREOP"), State("OP"), Message("turnOn")));
    result->transitions.push_back(Transition(State("OP"), State("PREOP"), Message("turnOff")));
#endif
    return result;
}

MachineClass *makePublisherMachineClass() {
    MachineClass *result = new MachineClass("MQTTPUBLISHER");
    result->parameters.push_back(Parameter("broker"));
    result->parameters.push_back(Parameter("topic"));
    result->parameters.push_back(Parameter("message"));
    return result;
}

MachineClass *makeSubscriberMachineClass() {
    MachineClass *result = new MachineClass("MQTTSUBSCRIBER");
    result->parameters.push_back(Parameter("broker"));
    result->parameters.push_back(Parameter("topic"));
    result->setOption("message", 0); //TODO: exported code cannot handle string messages
    return result;
}

MachineClass *makeBrokerMachineClass() {
    MachineClass *result = new MachineClass("MQTTBROKER");
    result->parameters.push_back(Parameter("host"));
    result->parameters.push_back(Parameter("port"));
    // TODO: Express the idea of optional parameters
    //result->parameters.push_back(Parameter("username"));
    //result->parameters.push_back(Parameter("password"));
    result->disableAutomaticStateChanges();
    return result;
}

MachineClass *makeConditionMachineClass() {
    MachineClass *result = new MachineClass("CONDITION");
    result->addState("true");
    result->addState("false");
    result->default_state = State("false");
    return result;
}

MachineClass *makeFlagMachineClass() {
    MachineClass *result = new MachineClass("FLAG");
    result->addState("on");
    result->addState("off");
    result->default_state = State("off");
    result->initial_state = State("off");
    result->disableAutomaticStateChanges();
    result->transitions.push_back(Transition(State("off"), State("on"), Message("turnOn")));
    result->transitions.push_back(Transition(State("on"), State("off"), Message("turnOff")));
    return result;
}

MachineClass *makeVariableMachineClass() {
    MachineClass *result = new MachineClass("VARIABLE");
    result->addState("ready");
    result->initial_state = State("ready");
    result->disableAutomaticStateChanges();
    result->parameters.push_back(Parameter("VAL_PARAM1"));
    result->setOption("VALUE", "VAL_PARAM1");
    return result;
}

MachineClass *makeConstantMachineClass() {
    MachineClass *result = new MachineClass("CONSTANT");
    result->addState("ready");
    result->initial_state = State("ready");
    result->disableAutomaticStateChanges();
    result->parameters.push_back(Parameter("VAL_PARAM1"));
    result->setOption("VALUE", "VAL_PARAM1");
    return result;
}

MachineClass *makeExternalMachineClass() {
    MachineClass *result = new MachineClass("EXTERNAL");
    result->setOption("HOST", "localhost");
    result->setOption("PORT", 5600);
    result->setOption("PROTOCOL", "ZMQ");
    return result;
}

#ifndef EC_SIMULATOR
MachineClass *makeEtherCatWorkingCounterMachineClass() {
    MachineClass *result = new MachineClass("ETHERCAT_WORKINGCOUNTER");
    result->addState("ZERO");
    result->addState("INCOMPLETE");
    result->addState("COMPLETE");
    result->initial_state = State("ZERO");
    result->disableAutomaticStateChanges();
    result->setProperty("VALUE", Value(0));
    return result;
}

MachineClass *makeEtherCatLinkStatusMachineClass() {
    MachineClass *result = new MachineClass("ETHERCAT_LINKSTATUS");
    result->addState("DOWN");
    result->addState("UP");
    result->initial_state = State("DOWN");
    result->disableAutomaticStateChanges();
    return result;
}

/**
 * One machine per elc domain_config_id (ECDomain_<id>).
 * States track WC/validity for that domain only. N domains → N machines
 * on L_ECDomains; plant LPC pulls a REFERENCE by domain_id (see DOMAINREF).
 */
MachineClass *makeEtherCatDomainMachineClass() {
    MachineClass *result = new MachineClass("ETHERCAT_DOMAIN");
    result->addState("INVALID");
    result->addState("INCOMPLETE");
    result->addState("COMPLETE");
    result->initial_state = State("INVALID");
    result->disableAutomaticStateChanges();
    result->setProperty("domain_id", Value(0));
    result->setProperty("valid", Value(0));
    result->setProperty("armed", Value(0));
    result->setProperty("rearm", Value(0));
    result->setProperty("status_known", Value(0));
    result->setProperty("wc", Value(0));
    result->setProperty("wc_state", Value(0));
    result->setProperty("faults", Value(0));
    result->setProperty("slave_states", Value(0));
    result->setProperty("base_offset", Value(0));
    result->setProperty("domain_size", Value(0));
    return result;
}

MachineClass *makeEtherCatBusMachineClass() {
    MachineClass *result = new MachineClass("ETHERCAT_BUS");
    {
        State *init = result->findMutableState("INIT");
        if (!init) {
            init = new State("INIT");
            result->states.push_back(init);
        }
        init->setEnterFunction(ECInterface::setup);
    }
    result->addState("DISCONNECTED");
    result->addState("CONNECTED");
    result->addState("CONFIG");
    result->addState("ACTIVE");
    result->addState("ERROR");
    result->initial_state = State("INIT");
    result->setProperty("tolerance", Value(10));
    result->disableAutomaticStateChanges();
    MachineCommandTemplate *mc = new MachineCommandTemplate("activate", "");
    result->receives.insert(std::make_pair(Message("activate"), mc));
    mc = new MachineCommandTemplate("deactivate", "");
    result->receives.insert(std::make_pair(Message("deactivate"), mc));
    //  result->transitions.push_back(Transition(State("CONFIG"), State("ACTIVE"), Message("activate")));
    //  result->transitions.push_back(Transition(State("ACTIVE"), State("CONFIG"), Message("deactivate")));
    return result;
}

MachineClass *makeSdoEntryMachineClass() {
    MachineClass *mc_sdo = new MachineClass("SDOENTRY");
    mc_sdo->addState("ready");
    mc_sdo->initial_state = State("ready");
    mc_sdo->disableAutomaticStateChanges();
    mc_sdo->parameters.push_back(Parameter("MODULE"));
    mc_sdo->parameters.push_back(Parameter("INDEX"));
    mc_sdo->parameters.push_back(Parameter("SUBINDEX"));
    mc_sdo->parameters.push_back(Parameter("SIZE"));
    mc_sdo->parameters.push_back(Parameter("OFFSET"));
    mc_sdo->setOption("VALUE", 0);
    mc_sdo->setOption("poll_interval", 0);
    return mc_sdo;
}

#endif

void predefine_special_machines() {
    char host_name[100];
    int err = gethostname(host_name, 100);
    if (err == -1) {
        strcpy(host_name, "localhost");
    }

    auto settings_class = makeSettingsClass(host_name);
    makeClockworkClass();
    makePointMachineClass();
    makeStatusFlagMachineClass();
    makeAnalogueInMachineClass();
    makeCounterMachineClass();
    makeDigitalValueMachineClass();
    makeRateEstimatorMachineClass();
    makeCounterRateMachineClass();
    makeAnalogueOutputMachineClass();
    auto list_class = makeListMachineClass();
    makeReferenceMachineClass();

    makeModuleMachineClass();
    makePublisherMachineClass();
    makeSubscriberMachineClass();
    makeBrokerMachineClass();
    makeConditionMachineClass();
    makeFlagMachineClass();
    makeVariableMachineClass();
    makeConstantMachineClass();
    makeExternalMachineClass();

#ifndef EC_SIMULATOR
    auto mcwc = makeEtherCatWorkingCounterMachineClass();
    auto mcls = makeEtherCatLinkStatusMachineClass();
    auto mcec = makeEtherCatBusMachineClass();
    auto mced = makeEtherCatDomainMachineClass();
    (void)mced; // registered via all_machine_classes / factory by type name

    MachineInstance *miwc =
        MachineInstanceFactory::create("ETHERCAT_WC", "ETHERCAT_WORKINGCOUNTER");
    miwc->setProperties(mcwc->getProperties());
    miwc->setStateMachine(mcwc);
    miwc->setDefinitionLocation("Internal", 0);
    machines["ETHERCAT_WC"] = miwc;

    MachineInstance *mils = MachineInstanceFactory::create("ETHERCAT_LS", "ETHERCAT_LINKSTATUS");
    mils->setProperties(mcls->getProperties());
    mils->setStateMachine(mcls);
    mils->setDefinitionLocation("Internal", 0);
    machines["ETHERCAT_LS"] = mils;

    MachineInstance *miec = MachineInstanceFactory::create("ETHERCAT", "ETHERCAT_BUS");
    miec->setProperties(mcec->getProperties());
    miec->setStateMachine(mcec);
    miec->addLocal("counter", miwc);
    miec->addLocal("link", mils);
    miec->setDefinitionLocation("Internal", 0);
    machines["ETHERCAT"] = miec;

    // Populated after topology load with one ETHERCAT_DOMAIN per domain_config_id.
    MachineInstance *domains =
        MachineInstanceFactory::create("L_ECDomains", "LIST");
    domains->setProperties(list_class->getProperties());
    domains->setStateMachine(list_class);
    domains->setDefinitionLocation("Internal", 0);
    machines["L_ECDomains"] = domains;

#ifdef USE_SDO
    auto mc_sdo = makeSdoEntryMachineClass();
#endif //USE_SDO
#endif

    MachineInstance *settings = MachineInstanceFactory::create("SYSTEM", "SYSTEMSETTINGS");
    machines["SYSTEM"] = settings;
    settings->setProperties(settings_class->getProperties());
    settings->setStateMachine(settings_class);
    settings->setDefinitionLocation("Internal", 0);

    MachineInstance *channels = MachineInstanceFactory::create("CHANNELS", "LIST");
    machines["CHANNELS"] = channels;
    channels->setProperties(list_class->getProperties());
    channels->setStateMachine(list_class);

    ClockworkInterpreter::instance()->setup(settings);
    settings->setValue("NAME", Value(device_name(), Value::t_string));
}

// ENTER / LEAVE name a state, and a name that matches no state in the class (or
// in a class it inherits from) attaches to nothing: the action never runs and
// nothing is reported. Catch those names here, after the whole class is known,
// so that a forward reference within the body is not a false positive.
//
// This is a warning, not an error: removing a STATE while leaving its ENTER /
// LEAVE in place is a normal thing to do while testing a program.
static bool sameIgnoringCase(const std::string &a, const std::string &b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) {
            return false;
        }
    }
    return true;
}

static void warnOnUnmatchedStateActions(MachineClass *mc) {
    std::set<std::string> reported;
    for (std::multimap<Message, MachineCommandTemplate *>::const_iterator it = mc->receives.begin();
         it != mc->receives.end(); ++it) {
        const Message &msg = it->first;
        if (!msg.isEnter() && !msg.isLeave()) {
            continue;
        }
        const bool is_enter = msg.isEnter();
        const std::string suffix = is_enter ? "_enter" : "_leave";
        const std::string &name = msg.getText();
        if (name.size() <= suffix.size() ||
            name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) {
            continue;
        }
        const std::string state = name.substr(0, name.size() - suffix.size());
        bool found = false;
        std::string suggestion;
        for (MachineClass *c = mc; c && !found; c = c->parent) {
            if (c->findState(state.c_str())) {
                found = true;
                break;
            }
            // A case-only difference is the common typo, so offer the real name.
            for (std::list<State *>::const_iterator s = c->states.begin();
                 s != c->states.end() && suggestion.empty(); ++s) {
                if (*s && sameIgnoringCase((*s)->getName(), state)) {
                    suggestion = (*s)->getName();
                }
            }
        }
        if (found) {
            continue;
        }
        if (!reported.insert(state + (is_enter ? "E" : "L")).second) {
            continue;
        }
        std::cerr << "## - Warning: " << mc->name << " has " << (is_enter ? "ENTER " : "LEAVE ")
                  << state << " but no such state, so that action will never run";
        if (!suggestion.empty()) {
            std::cerr << " (did you mean " << suggestion << "?)";
        }
        std::cerr << "\n";
    }
}

void semantic_analysis() {

    std::map<std::string, MachineInstance *> machine_instances;

    std::map<std::string, MachineInstance *>::const_iterator iter = machines.begin();
    while (iter != machines.end()) {
        MachineInstance *m = (*iter).second;
        if (!m) {
            std::stringstream ss;
            ss << "## - Warning: machine table entry " << (*iter).first << " has no machine";
            ++num_errors;
            error_messages.push_back(ss.str());
        }
        else {
            machine_instances[m->fullName()] = m;
        }
        iter++;
    }

    // display machine classes and build a map of names to classes
    // also move the DEFAULT stable state to the end
    BOOST_FOREACH (MachineClass *mc, MachineClass::all_machine_classes) {
        if (mc->stable_states.size()) {
            size_t n = mc->stable_states.size();
            size_t i;
            // find the default state and move it to the end of the stable state tests
            for (i = 0; i < n - 1; ++i) {
                if (mc->stable_states[i].condition.predicate &&
                    mc->stable_states[i].condition.predicate->priority == 1) {
                    break;
                }
            }
            if (i < n - 1) {
                StableState tmp = mc->stable_states[i];
                while (i < n - 1) {
                    mc->stable_states[i] = mc->stable_states[i + 1];
                    ++i;
                }
                mc->stable_states[n - 1] = tmp;
            }
            mc->collectTimerPredicates();
        }
        MachineClass::machine_classes[mc->name] = mc;
        if (RecordClass::isRecord(mc)) {
            unsigned keys = RecordClass::keyColumnCount(mc);
            if (keys == 0) {
                if (RecordClass::isView(mc)) {
                    std::cerr << "## - Warning: RECORD " << mc->name << " has no KEY OPTION\n";
                }
                else {
                    std::stringstream ss;
                    ss << "## - Error: RECORD " << mc->name << " has no KEY OPTION";
                    error_messages.push_back(ss.str());
                    ++num_errors;
                }
            }
            else if (keys > 1) {
                std::stringstream ss;
                ss << "## - Error: RECORD " << mc->name
                   << " has multiple KEY OPTIONS; v1 allows one";
                error_messages.push_back(ss.str());
                ++num_errors;
            }
        }
        warnOnUnmatchedStateActions(mc);
    }
    // setup references for each global
    BOOST_FOREACH (MachineClass *mc, MachineClass::all_machine_classes) {
        if (!mc->global_references.empty()) {
            std::pair<std::string, MachineInstance *> node;
            BOOST_FOREACH (node, mc->global_references) {
                if (machines.count(node.first) == 0) {
                    std::stringstream ss;
                    ss << "## - Warning: Cannot find a global machine or variable named "
                       << node.first;
                    error_messages.push_back(ss.str());
                    ++num_errors;
                }
                else {
                    mc->global_references[node.first] = machines[node.first];
                }
            }
        }
    }

    // display all machine instances and link classes to their instances
    DBG_PARSER << "******* Definitions\n";
    std::list<MachineInstance *>::iterator m_iter = MachineInstance::begin();
    while (m_iter != MachineInstance::end()) {
        MachineInstance *m = *m_iter++;
        std::map<std::string, MachineClass *>::iterator c_iter = MachineClass::machine_classes.find(m->_type);
        if (c_iter == MachineClass::machine_classes.end()) {
            std::stringstream ss;
            ss << "## - Error: class " << m->_type << " not found for machine " << m->getName();
            error_messages.push_back(ss.str());
            ++num_errors;
        }
        else if ((*c_iter).second) {
            MachineClass *machine_class = (*c_iter).second;
            m->setStateMachine(machine_class);
            // make sure that analogue machines have a value property
            if (machine_class->name == "ANALOGOUTPUT" || machine_class->name == "ANALOGINPUT" ||
                machine_class->name == "COUNTER" || machine_class->name == "COUNTERRATE" ||
                machine_class->name == "RATEESTIMATOR") {
                m->properties.add("VALUE", 0, SymbolTable::NO_REPLACE);
            }
            if (machine_class->name == "COUNTERRATE" || machine_class->name == "RATEESTIMATOR") {
                m->properties.add("position", 0, SymbolTable::NO_REPLACE);
                if (machine_class->name == "COUNTERRATE") {
                    MachineInstance *pos = m->lookup(m->parameters[0]);
                    if (pos) {
                        pos->setValue("VALUE", 0);
                    }
                }
            }
        }
        else {
            std::stringstream ss;
            ss << "Error: no state machine defined for instance " << (*c_iter).first;
            error_messages.push_back(ss.str());
            ++num_errors;
        }
    }

    // stitch the definitions together

    // check the parameter count of the instantiated machine vs the machine class and raise an error if necessary
    m_iter = MachineInstance::begin();
    while (m_iter != MachineInstance::end()) {
        MachineInstance *mi = *m_iter++;
        DBG_PARSER << "Machine " << mi->getName() << " (" << mi->_type << ") has "
                   << mi->parameters.size() << " parameters\n";
        if (!mi->getStateMachine()) {
            continue;
        }

        size_t num_sm_params = mi->getStateMachine()->parameters.size();
        if (mi->getStateMachine() && mi->parameters.size() != num_sm_params) {
            // the POINT class is special; it can have either 2 or 3 parameters
            const std::string &sm_name = mi->getStateMachine()->name;
            if (sm_name == "LIST") {
                DBG_PARSER << "List has " << num_sm_params << " parameters\n";
            }
            else if (((sm_name == "POINT" || sm_name == "COUNTER" ||
                       sm_name == "DIGITALVALUE" || sm_name == "ANALOGOUTPUT" ||
                       sm_name == "STATUS_FLAG" || sm_name == "INPUTBIT" ||
                       sm_name == "OUTPUTBIT" || sm_name == "INPUTREGISTER" ||
                       sm_name == "OUTPUTREGISTER") &&
                      mi->parameters.size() >= 2 && mi->parameters.size() <= 4) ||
                     (sm_name == "ANALOGINPUT" &&
                      mi->parameters.size() >= 2 && mi->parameters.size() <= 5) ||
                     (sm_name == "MQTTBROKER" && (num_sm_params == 2 || num_sm_params == 4)) ||
                     (sm_name == "COUNTERRATE" &&
                      (mi->parameters.size() == 1 ||
                       (mi->parameters.size() >= 3 && mi->parameters.size() <= 5)))
#ifdef USE_SDO
                     || (sm_name == "SDOENTRY" && (num_sm_params == 4 || num_sm_params == 5))
#endif //USE_SDO
            ) {
            }
            else {
                std::stringstream ss;
                ss << "## - Error: Machine " << sm_name << " requires " << num_sm_params
                   << " parameters but instance " << mi->getName() << " has "
                   << mi->parameters.size() << std::flush;
                std::string s = ss.str();
                ++num_errors;
                error_messages.push_back(s);
            }
        }

        // for each of the machine instance's symbol parameters,
        //  find a reference to the machine instance corresponding to the given name
        //  and raise a warning if necessary. ( should this warning be an error?)
        for (unsigned int i = 0; i < mi->parameters.size(); i++) {
            Value p_i = mi->parameters[i].val;
            if (p_i.kind == Value::t_symbol) {
                DBG_PARSER << "  parameter " << i << " " << p_i.sValue << " ("
                           << mi->parameters[i].real_name << ")\n";
                MachineInstance *found =
                    mi->lookup(mi->parameters[i]); // uses the real_name field and caches the result
                if (found) {
                    // special check of parameter types for points
                    if (mi->_type == "POINT" && i == 0 && found->_type != "MODULE" &&
                        found->_type != "MQTTBROKER") {
                        std::stringstream ss;
                        ss << "Error: in the definition of " << mi->getName() << ", " << p_i.sValue
                           << " has type " << found->_type << " but should be MODULE or MQTTBROKER";
                        std::string s = ss.str();
                        ++num_errors;
                        error_messages.push_back(s);
                    }
                    else {
                        DBG_PARSER << " linked machine " << found->getName() << " as parameter "
                                   << i << "\n";
                        mi->parameters[i].machine = found;
                        found->addDependancy(mi);
                        mi->listenTo(found);
                    }
                }
                else {
                    const Value &prop = mi->getValue(mi->parameters[i].real_name);
                    if (prop != SymbolTable::Null) {
                        mi->parameters[i].val = prop;
                        mi->parameters[i].machine = 0;
                    }
                    else {
                        std::stringstream ss;
                        ss << "Error: no instance " << p_i.sValue << " ("
                           << mi->parameters[i].real_name << ")" << " found for " << mi->getName();
                        error_messages.push_back(ss.str());
                        MessageLog::instance()->add(ss.str().c_str());
                        ++num_errors;
                    }
                }
            }
            else {
                DBG_PARSER << "  parameter " << i << " " << p_i << "\n";
            }
        }
        // make sure that local machines have correct links to their
        // parameters
        DBG_PARSER << "fixing parameter references for locals in " << mi->getName() << "\n";
        for (unsigned int i = 0; i < mi->locals.size(); ++i) {
            DBG_PARSER << "   " << i << ": " << mi->locals[i].val << "\n";

            MachineInstance *m = mi->locals[i].machine;
            // fixup real names of parameters that are passed as parameters to our locals
            for (unsigned int j = 0; j < m->parameters.size(); ++j) {
                Parameter &p = m->parameters[j];
                if (p.val.kind == Value::t_symbol) {
                    for (unsigned int k = 0; k < mi->parameters.size(); ++k) {
                        Value p_k = mi->parameters[k].val;
                        if (p_k.kind == Value::t_symbol && p.val == p_k) {
                            p.real_name = mi->parameters[k].real_name;
                            break;
                        }
                    }
                    // no matching name in the parameter list, is a local machine being passed?
                    for (unsigned int k = 0; k < mi->locals.size(); ++k) {
                        if (p.val == mi->locals[k].machine->getName()) {
                            p.real_name = mi->getName() + ".";
                            p.real_name += p.val.sValue;
                            m->parameters[j].machine = mi->locals[k].machine;
                            break;
                        }
                    }
                }
            }
            for (unsigned int j = 0; j < m->parameters.size(); ++j) {
                Parameter &p = m->parameters[j];
                if (p.val.kind == Value::t_symbol) {
                    DBG_PARSER << "      " << j << ": " << p.val << "\n";
                    if (p.real_name.length() == 0) {
                        p.machine = mi->lookup(p.val);
                        if (p.machine) {
                            p.real_name = p.machine->getName();
                        }
                    }
                    else {
                        p.machine = mi->lookup(p);
                    }
                    if (p.machine) {
                        p.machine->addDependancy(m);
                        m->listenTo(p.machine);
                        DBG_PARSER << " linked parameter " << j << " of local " << m->getName()
                                   << " (" << m->parameters[j].val << ") to "
                                   << p.machine->getName() << "\n";
                    }
                    else {
                        std::stringstream ss;
                        ss << "## - Error: local " << m->getName() << " for machine "
                           << mi->getName() << " sends an unknown parameter " << p.val
                           << " at position: " << j;
                        error_messages.push_back(ss.str());
                        ++num_errors;
                    }
                }
            }
        }
    }

    // setup triggered actions for the stable states for each machine
    std::list<MachineInstance *>::iterator am_iter = MachineInstance::begin();
    am_iter = MachineInstance::begin();
    while (am_iter != MachineInstance::end()) {
        MachineInstance *mi = *am_iter++;
        if (mi->getStateMachine()) {
            BOOST_FOREACH (StableState &ss, mi->stable_states) {
                /*  ss.condition(mi); // evaluate the conditions to prep caches and dependancies
                    for (unsigned int i=0; i<mi->locals.size(); ++i) {
                    MachineInstance *local = mi->locals[i].machine;
                    if (local){
                        BOOST_FOREACH(StableState &lmss, local->stable_states) {
                            lmss.condition(local);
                            if (lmss.condition.predicate && lmss.condition.predicate->error()) {
                                //++num_errors; // dont' abort at this point
                                error_messages.push_back(lmss.condition.predicate->errorString());
                            }
                        }
                    }
                    }*/
                if (ss.condition.predicate->usesTimer(ss.timer_val)) {
                    ss.uses_timer = true;
                }
                bool subcond_uses_timer = false;
                if (ss.subcondition_handlers) {
                    BOOST_FOREACH (ConditionHandler &ch, *ss.subcondition_handlers) {
                        if (ch.condition.predicate &&
                            ch.condition.predicate->usesTimer(ch.timer_val)) {
                            ch.uses_timer = true;
                            // Accumulate: without this the machine-level flag
                            // below is never set for a machine whose only timers
                            // live in subconditions, so `SHOW MACHINE` reports
                            // "no timer" for a machine that has them.
                            subcond_uses_timer = true;
                        }
                        else {
                            ch.uses_timer = false;
                        }
                    }
                }
                if (subcond_uses_timer || ss.uses_timer) {
                    mi->uses_timer = true;
                    continue;
                }
            }
        }
    }

    // make sure that references to globals are configured with dependencies
    am_iter = MachineInstance::begin();
    while (am_iter != MachineInstance::end()) {
        MachineInstance *mi = *am_iter++;
        if (mi->getStateMachine()) {
            std::pair<std::string, MachineInstance *> node;
            BOOST_FOREACH (node, mi->getStateMachine()->global_references) {
                if (node.second) {
                    node.second->addDependancy(mi);
                    mi->listenTo(node.second);
                }
                else {
                    char buf[100];
                    snprintf(buf, 100, "machine %s cannot find a global machine called: %s\n",
                             mi->getName().c_str(), node.first.c_str());
                    MessageLog::instance()->add(buf);
                    DBG_INITIALISATION << "Warning: " << node.first
                                       << " has no machine when settingup globals\n";
                }
            }
        }
        else {
            char buf[100];
            snprintf(buf, 100, "machine %s does not have a state machine\n", mi->getName().c_str());
            MessageLog::instance()->add(buf);
        }
    }

    // add receives_function entries for each machine to ensure real_name messages are captured
    m_iter = MachineInstance::begin();
    while (m_iter != MachineInstance::end()) {
        MachineInstance *mi = *m_iter++;

        std::list<std::pair<Message, MachineCommand *>> to_add;
        std::pair<Message, MachineCommand *> rcv;
        BOOST_FOREACH (rcv, mi->receives_functions) {
            if (rcv.first.getText().find('.') != std::string::npos) {
                to_add.push_back(rcv);
            }
        }

        BOOST_FOREACH (rcv, to_add) {
            std::string machine(rcv.first.getText());
            std::string event(machine);
            machine.erase(machine.find('.'));
            event = event.substr(event.find('.') + 1);
            MachineInstance *source = mi->lookup(machine);
            if (!source) {
                std::stringstream ss;
                ss << machine << ": Unknown machine " << machine << " when preparing statement "
                   << rcv.first.getText() << "\n";
                error_messages.push_back(ss.str());
                ++num_errors;
                DBG_INITIALISATION << ss.str() << "\n";
            }

            if (source && source->getName() != machine) {
                //DBG_MSG << "duplicating receive function for " << mi->getName() << " from " << source->getName() << " (" << machine << ")" << "\n";
                event = source->getName() + "." + event;
                mi->receives_functions.insert(std::make_pair(Message(event.c_str()), rcv.second));
            }
        }
    }

    // reorder the list of machines in reverse order of dependence
    MachineInstance::sort();
}

char *getFilePath(const char *fname, char *buf, size_t buf_size) {
    if (!buf_size) {
        return 0;
    }
    buf[0] = 0;
    if (fname[0] == '/') { /* absolute path already given */
        if (buf_size > strlen(fname)) {
            strncpy(buf, fname, buf_size);
        }
        else {
            return 0;
        }
    }
    else {
        size_t len;
        if (!getcwd(buf, buf_size) || errno != 0) {
            return 0;
        }
        len = strlen(buf);
        if (buf_size > len + strlen(fname) + 1) {
            snprintf(buf + len, buf_size - strlen(fname) - 1, "/%s", fname);
        }
        else {
            return 0; /* buffer not big enough */
        }
    }
    return buf;
}

int loadOptions(int argc, const char *argv[], std::list<std::string> &files) {
    const char *logfilename = NULL;
    long maxlogsize = 20000;

    /* check for commandline options, later we process config files in the order they are named */
    int i = 1;
    while (i < argc) {
        if (strcmp(argv[i], "-v") == 0) {
            set_verbose(1);
        }
        else if (strcmp(argv[i], "-t") == 0) {
            set_test_only(1);
        }
        else if (strcmp(argv[i], "--parse-only") == 0) {
            set_parse_only(1);
        }
        else if (strcmp(argv[i], "-l") == 0 && i < argc - 1) {
            logfilename = argv[++i];
        }
        /*        else if (strcmp(argv[i], "-s") == 0 && i < argc-1)
                    maxlogsize = strtol(argv[++i], NULL, 10);
        */
        else if (strcmp(argv[i], "-i") == 0 && i < argc - 1) { // initialise from persistent store
            char buf[200];
            //if (getFilePath(argv[++i], buf, 200))
            set_persistent_store(argv[++i] /*strdup(buf)*/);
            /*  else {
                char err[100];
                if (errno == 0)
                    snprintf(err, 100, "failed to get path for %s", argv[i]);
                else
                    snprintf(err, 100, "failed to get path for %s: %s", argv[i], strerror(errno));

                MessageLog::instance()->add(err);
                }
            */
        }
        else if (strcmp(argv[i], "-e") == 0 && i < argc - 1) {
            set_ethercat_adapter(argv[++i]);
        }
        else if (strcmp(argv[i], "-c") == 0 && i < argc - 1) { // debug config file
            set_debug_config(argv[++i]);
        }
        else if (strcmp(argv[i], "-m") == 0 && i < argc - 1) { // modbus mapping file
            set_modbus_map(argv[++i]);
        }
        else if (strcmp(argv[i], "-g") == 0 && i < argc - 1) { // dependency graph file
            set_dependency_graph(argv[++i]);
        }
        else if (strcmp(argv[i], "-r") == 0 && i < argc - 1) { // dependency graph root
            set_graph_root(argv[++i]);
        }
        else if (strcmp(argv[i], "-p") == 0 && i < argc - 1) { // publisher port
            set_publisher_port((int)strtol(argv[++i], 0, 10), true);
        }
        else if (strcmp(argv[i], "-ps") == 0 && i < argc - 1) { // persistent store port
            set_persistent_store_port((int)strtol(argv[++i], 0, 10));
        }
        else if (strcmp(argv[i], "-mp") == 0 && i < argc - 1) { // modbus port
            set_modbus_port((int)strtol(argv[++i], 0, 10));
        }
        else if (strcmp(argv[i], "-cp") == 0 && i < argc - 1) { // command port
            set_command_port((int)strtol(argv[++i], 0, 10), true);
        }
        else if (strcmp(argv[i], "--name") == 0 && i < argc - 1) { // set the system name
            set_device_name(argv[++i]);
        }
        else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argc, argv);
            set_help_only(1);
            return 0;
        }
        else if (strcmp(argv[i], "--mqtt") == 0 || strcmp(argv[i], "--enable-mqtt") == 0) {
            // cw: opt-in MQTT connect. iod-elc always starts MQTT and ignores this.
            set_mqtt_enabled(1);
        }
        else if ((strcmp(argv[i], "--setup-recipe") == 0 || strcmp(argv[i], "-R") == 0) &&
                 i < argc - 1) {
            // Repeatable. Optional @positions suffix: path@29-33
            const char *arg = argv[++i];
            const char *at = strchr(arg, '@');
            if (at && at != arg) {
                std::string path(arg, at);
                elc_setup_recipe_add(path.c_str());
                elc_setup_recipe_set_last_positions(at + 1);
            }
            else {
                elc_setup_recipe_add(arg);
            }
        }
        else if (strcmp(argv[i], "--setup-positions") == 0 && i < argc - 1) {
            elc_setup_recipe_set_last_positions(argv[++i]);
        }
        else if (strcmp(argv[i], "--setup-domain") == 0 && i < argc - 1) {
            elc_setup_recipe_set_last_domain(strtoul(argv[++i], nullptr, 0));
        }
        else if (strcmp(argv[i], "--setup-product") == 0 && i < argc - 1) {
            elc_setup_recipe_set_last_product(strtoul(argv[++i], nullptr, 0));
        }
        else if (strcmp(argv[i], "--setup-vendor") == 0 && i < argc - 1) {
            elc_setup_recipe_set_last_vendor(strtoul(argv[++i], nullptr, 0));
        }
        else if (strcmp(argv[i], "--stats") == 0) { // do not keep stats
            enable_statistics(true);
        }
        else if (strcmp(argv[i], "--nostats") == 0) { // do keep stats
            enable_statistics(false);
        }
        else if (strcmp(argv[i], "--export_c") == 0) { // generate c code
            set_export_to_c(true);
        }
        else if (strcmp(argv[i], "--config") == 0) { // use a config file
            Configuration conf(argv[++i]);
            int ecat_cpu = conf.asInt("ethercat_thread_cpu_affinity");
            if (ecat_cpu) {
                set_cpu_affinity("ethercat", ecat_cpu);
            }
            int proc_cpu = conf.asInt("processing_thread_cpu_affinity");
            if (proc_cpu) {
                set_cpu_affinity("processing", proc_cpu);
            }
            int ecat_priority = conf.asInt("ethercat_thread_rt_priority");
            if (ecat_priority) {
                set_thread_rt_priority("ethercat", ecat_priority);
            }
            int ecat_timer_priority = conf.asInt("ethercat_timer_thread_rt_priority");
            if (ecat_timer_priority) {
                set_thread_rt_priority("ethercat_timer", ecat_timer_priority);
            }
        }
#if 0
        // disabled this code as it isn't working properly yet
        else if (strcmp(argv[i], "--fix-invalid") == 0) {
            std::string abort = argv[++i];
            bool val = fix_invalid_transitions();
            if (abort == "true") {
                val = true;
            }
            else if (abort == "false") {
                val = false;
            }
            set_fix_invalid_transitions(val);
        }
#endif
        else if (*(argv[i]) == '-' && strlen(argv[i]) > 1) {
            usage(argc, argv);
            return 2;
        }
        else if (*(argv[i]) == '-') {
            files.push_back(argv[i]);
        }
        else {
            struct stat file_stat;
            int err = stat(argv[i], &file_stat);
            if (err == -1) {
                std::cerr << "Error: " << strerror(errno) << " checking file type for " << argv[i]
                          << "\n";
            }
            else if (file_stat.st_mode & S_IFDIR) {
                listDirectory(argv[i], files);
            }
            else {
                files.push_back(argv[i]);
            }
        }
        i++;
    }

    // redirect output to the logfile if given TBD use Logger::setOutputStream..
    if (logfilename && strcmp(logfilename, "-") != 0) {
        int ferr;
        ferr = fflush(stdout);
        if (ferr == -1) {
            perror("fflush(stdout)");
        }
        ferr = fflush(stderr);
        if (ferr == -1) {
            perror("fflush(stderr)");
        }
        stdout = freopen(logfilename, "w+", stdout);
        ferr = dup2(1, 2);
        if (ferr == -1) {
            perror("dup2");
        }
    }

    if (!modbus_map()) {
        set_modbus_map("modbus_mappings.txt");
    }
    if (!debug_config()) {
        set_debug_config("iod.conf");
    }

    DBG_PARSER << (argc - 1) << " arguments\n";
    return 0;
}

int loadConfig(std::list<std::string> &files) {
    struct timeval now_tv;
    tzset(); /* this initialises the tz info required by ctime().  */
    srandom(static_cast<unsigned int>(microsecs()));

    if (!cw_framework_initialised) {
        int modbus_result = load_preset_modbus_mappings();
        if (modbus_result) {
            return modbus_result;
        }

        predefine_special_machines();
        cw_framework_initialised = true;
    }

    /* load configuration from files named on the commandline */
    int opened_file = 0;
    std::list<std::string>::iterator f_iter = files.begin();
    while (f_iter != files.end()) {
        const char *filename = (*f_iter).c_str();
        if (filename[0] != '-') {
            opened_file = 1;
            yyin = fopen(filename, "r");
            if (yyin) {
                DBG_PARSER << "Processing file: " << filename << "\n";
                reset_parser();
                yylineno = 1;
                yycharno = 1;
                yyfilename = filename;
                yyparse();
                fclose(yyin);
            }
            else {
                std::stringstream ss;
                ss << "## - Error: failed to load config: " << filename;
                error_messages.push_back(ss.str());
                ++num_errors;
            }
        }
        else if (strlen(filename) == 1) { /* '-' means stdin */
            opened_file = 1;
            DBG_PARSER << "\nProcessing stdin\n";
            yyfilename = "stdin";
            yyin = stdin;
            yylineno = 1;
            yycharno = 1;
            yyparse();
        }
        f_iter++;
    }

    if (!opened_file) {
        return 1;
    }

    if (num_errors > 0) {
        for (std::string &error : error_messages) {
            std::cerr << error << "\n";
        }
        printf("Errors detected. Aborting\n");
        return 2;
    }

    // construct machines that shadow those defined in channels
    ChannelDefinition::instantiateInterfaces();

    semantic_analysis();

    // display errors and warnings
    if (!error_messages.empty()) {
        std::cerr << "Errors detected\n";
        BOOST_FOREACH (std::string &error, error_messages) {
            std::cerr << error << "\n";
        }
        // abort if there were errors
        std::cerr << "Aborting\n";
        return 2;
    }

    DBG_PARSER << " Configuration loaded. " << MachineInstance::countAutomaticMachines()
               << " automatic machines\n";
    //MachineInstance::displayAutomaticMachines();
    return 0;
}

void enable_all_machines() {
    // enable all machines

    bool only_startup = MachineClass::machine_classes.count("STARTUP") > 0;
    auto m_iter = MachineInstance::begin();
    while (m_iter != MachineInstance::end()) {
        MachineInstance *m = *m_iter++;
        Value enable = m->getValue("startup_enabled");
        if (enable == SymbolTable::Null || enable == true) {
            if (!only_startup || (only_startup && m->_type == "STARTUP"))
                if (!m->isShadow()) {
                    m->enable();
                }
        }
        else {
            DBG_INITIALISATION << m->getName() << " is disabled at startup\n";
        }
    }
}

void disable_all_machines() {
    auto m_iter = MachineInstance::begin();
    while (m_iter != MachineInstance::end()) {
        MachineInstance *m = *m_iter++;
        if (!m->isShadow()) {
            m->disable();
        }
    }
}

// ---------------------------------------------------------------------------
// Persist load filter.
//
// This loader has always applied every store entry belonging to a machine that
// exists; the gate below is machine-level only. There is no per-property check,
// and setValue() ends in SymbolTable::add(ST_REPLACE), which *creates* the key
// when it is absent. A property dropped from the CW source is therefore
// re-created from the store on every boot, and persistd dumps it straight back
// -- it can never die.
//
// The filter admits a value only when the property is already on the instance
// before the store is applied, i.e. the source still sets it. That test must be
// made against the live instance table, not against a scan of .lpc files:
// classes such as VARIABLE are constructed in C++ and have no source
// declaration for VALUE, so a source-layer predicate would drop them.
//
//   IOD_PERSIST_FILTER      off (default) | dryrun | enforce
//   IOD_PERSIST_FILTER_LOG  optional path for the per-entry reject detail
//
// dryrun computes the decision, reports it, and applies everything as before.
// enforce additionally skips the rejected entries.
// ---------------------------------------------------------------------------

enum PersistFilterMode { PERSIST_FILTER_OFF, PERSIST_FILTER_DRYRUN, PERSIST_FILTER_ENFORCE };

static PersistFilterMode persist_filter_mode() {
    static int cached = -1;
    if (cached < 0) {
        const char *v = getenv("IOD_PERSIST_FILTER");
        if (!v || strcmp(v, "") == 0 || strcmp(v, "off") == 0) {
            cached = PERSIST_FILTER_OFF;
        }
        else if (strcmp(v, "enforce") == 0) {
            cached = PERSIST_FILTER_ENFORCE;
        }
        else if (strcmp(v, "dryrun") == 0) {
            cached = PERSIST_FILTER_DRYRUN;
        }
        else {
            fprintf(stderr, "IOD_PERSIST_FILTER: unknown value \"%s\", using off\n", v);
            cached = PERSIST_FILTER_OFF;
        }
    }
    return (PersistFilterMode)cached;
}

// NULL when the entry is admitted, otherwise a short stable reason string.
static const char *persist_entry_reject_reason(MachineInstance *m, const std::string &prop,
                                               bool only_persistent) {
    if (!m) {
        return "no-such-machine";
    }
    if (only_persistent && !(m->_type == "CONSTANT" || m->isPersistent())) {
        return "machine-not-persistent";
    }
    const MachineClass *mc = m->getStateMachine();
    if (mc && mc->hasPersistentProperties() && !mc->propertyIsPersistent(prop)) {
        return "not-per-field-persistent";
    }
    if (!m->properties.exists(prop.c_str())) {
        return "not-on-instance";
    }
    return 0;
}

void load_properties_file(const std::string &filename, bool only_persistent) {
    PersistentStore store(filename);
    std::string store_error;
    if (!store.load(&store_error)) {
        std::cerr << "PERSISTENT STORE LOAD FAILED: " << store_error << "\n" << std::flush;
        FileLogger fl(program_name);
        fl.f() << "PERSISTENT STORE LOAD FAILED: " << store_error << "\n" << std::flush;
        return;
    }

    const PersistFilterMode filter_mode = persist_filter_mode();

    // Accounting pass. This walks the store rather than the machine list so that
    // entries naming a machine that no longer exists are counted too -- the
    // apply loop below never sees them.
    std::vector<std::string> reject_detail;
    std::map<std::string, uint64_t> reject_by_reason;
    uint64_t entries = 0, accepted = 0, rejected = 0, would_change = 0;
    if (filter_mode != PERSIST_FILTER_OFF) {
        std::map<std::string, MachineInstance *> by_full_name;
        for (auto it = MachineInstance::begin(); it != MachineInstance::end(); ++it) {
            if (*it) {
                by_full_name[(*it)->fullName()] = *it;
            }
        }
        std::map<std::string, std::map<std::string, Value>>::const_iterator me =
            store.init_values.begin();
        while (me != store.init_values.end()) {
            std::map<std::string, MachineInstance *>::const_iterator mi = by_full_name.find(me->first);
            MachineInstance *m = (mi == by_full_name.end()) ? 0 : mi->second;
            std::map<std::string, Value>::const_iterator pe = me->second.begin();
            while (pe != me->second.end()) {
                ++entries;
                const char *why = persist_entry_reject_reason(m, pe->first, only_persistent);
                if (!why) {
                    ++accepted;
                }
                else {
                    ++rejected;
                    ++reject_by_reason[why];
                    // "would_change": the current code applies this entry, so the
                    // filter is what stops it. The other reasons were already
                    // skipped before this change.
                    if (m && (!only_persistent || m->_type == "CONSTANT" || m->isPersistent())) {
                        ++would_change;
                    }
                    std::ostringstream row;
                    row << me->first << " " << pe->first << " " << pe->second << "  # " << why;
                    reject_detail.push_back(row.str());
                }
                ++pe;
            }
            ++me;
        }

        std::ostringstream summary;
        summary << "PERSIST_FILTER mode="
                << (filter_mode == PERSIST_FILTER_ENFORCE ? "enforce" : "dryrun")
                << " store=" << filename << " entries=" << entries << " accepted=" << accepted
                << " rejected=" << rejected << " would_change=" << would_change;
        std::map<std::string, uint64_t>::const_iterator r = reject_by_reason.begin();
        while (r != reject_by_reason.end()) {
            summary << " " << r->first << "=" << r->second;
            ++r;
        }
        {
            FileLogger fl(program_name);
            fl.f() << summary.str() << "\n" << std::flush;
        }
        const char *logpath = getenv("IOD_PERSIST_FILTER_LOG");
        if (logpath && *logpath) {
            std::ofstream out(logpath, std::ios::out | std::ios::trunc);
            if (out) {
                out << summary.str() << "\n";
                for (size_t i = 0; i < reject_detail.size(); ++i) {
                    out << reject_detail[i] << "\n";
                }
                out.close();
            }
            else {
                FileLogger fl(program_name);
                fl.f() << "PERSIST_FILTER could not write detail to " << logpath << "\n"
                       << std::flush;
            }
        }
    }

    // enable all persistent variables and set their value to the
    // value in the map.
    auto m_iter = MachineInstance::begin();
    while (m_iter != MachineInstance::end()) {
        MachineInstance *m = *m_iter++;
        if (m && (!only_persistent ||
                  (only_persistent && (m->_type == "CONSTANT" || m->isPersistent())))) {
            std::string name(m->fullName());
            std::map<std::string, std::map<std::string, Value>>::iterator found =
                store.init_values.find(name);
            if (found != store.init_values.end()) {
                std::map<std::string, Value> &list((*found).second);
                PersistentStore::PropertyPair node;
                BOOST_FOREACH (node, list) {
                    if (filter_mode == PERSIST_FILTER_ENFORCE &&
                        persist_entry_reject_reason(m, node.first, only_persistent)) {
                        continue;
                    }
                    int64_t v;
                    double d;
                    DBG_INITIALISATION << name << " initialising " << node.first << " to "
                                       << node.second << " " << node.second.kind << "\n";
                    if (node.second.kind == Value::t_bool || node.second.kind == Value::t_integer ||
                        node.second.kind == Value::t_float) {
                        m->setValue(node.first, node.second);
                    }
                    else if (node.second.asFloat(d)) {
                        m->setValue(node.first, d);
                    }
                    else if (node.second.asInteger(v)) {
                        m->setValue(node.first, v);
                    }
                    else {
                        m->setValue(node.first, node.second);
                    }
                }
            }
        }
    }
}

bool initialise_machines() {

    std::list<MachineInstance *>::iterator m_iter;

    if (persistent_store()) {
        load_properties_file(persistent_store(), true);
    }

    // prepare the list of machines that will be processed at idle time
    m_iter = MachineInstance::begin();
    int num_passive = 0;
    int num_active = 0;
    while (m_iter != MachineInstance::end()) {
        MachineInstance *mi = *m_iter++;
        mi->markActive();
    }

    enable_all_machines();

    // let channels start processing messages
    Channel::startChannels();
    return true;
}
