# Tests for M17Gateway. They build from the gateway's own sources into build/, and don't
# change or use the top-level build.
#
#	make -C tests		# build and run every test
#	make -C tests unit	# the unit tests only
#	make -C tests e2e	# the tests of the real gateway binary only
#
# The unit tests need a C++11 compiler and libmosquitto (with nlohmann/json). The e2e tests need python3, and build the
# gateway with the top-level Makefile first. With MQTT=0 both build without MQTT, as "make MQTT=0" does, and need
# neither library.

CXX      ?= c++
CXXFLAGS ?= -g -O1 -Wall -std=c++11 -pthread
PYTHON   ?= python3
# A command to run the test binary with, such as qemu-arm for a cross-compiled build
RUN      ?=

SRC   = ..
BUILD = build

# The gateway's sources the unit tests use: no main(), APRS or gpsd. Log.cpp publishes to MQTT,
# so the MQTT connection and libmosquitto come too.
GATEWAY_OBJECTS = Conf.o Log.o M17LSF.o M17Network.o M17Utils.o MQTTConnection.o Reflectors.o StopWatch.o Thread.o Timer.o UDPSocket.o Utils.o

TEST_OBJECTS = TestMain.o ConfTests.o M17LSFTests.o M17NetworkTests.o M17UtilsTests.o ReflectorsTests.o

CPPFLAGS = -DHAVE_LOG_H -DSOURCE_DIR='"$(abspath $(SRC))"' -I$(SRC) -Iunit

MQTTLIBS = -lmosquitto
ifeq ($(MQTT),0)
CPPFLAGS += -DNO_MQTT
MQTTLIBS =
endif

all:	unit e2e

unit:	$(BUILD)/unit-tests
	cd $(BUILD) && $(RUN) ./unit-tests

e2e:
	$(MAKE) -C $(SRC)
	$(PYTHON) e2e/run.py $(abspath $(SRC))/M17Gateway

$(BUILD)/unit-tests:	$(addprefix $(BUILD)/gw/,$(GATEWAY_OBJECTS)) $(addprefix $(BUILD)/,$(TEST_OBJECTS))
	$(CXX) $(CXXFLAGS) -o $@ $^ -lpthread $(MQTTLIBS)

$(BUILD)/gw/%.o:	$(SRC)/%.cpp | $(BUILD)/gw
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c -o $@ $<

$(BUILD)/%.o:	unit/%.cpp unit/Test.h unit/TempFile.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c -o $@ $<

$(BUILD) $(BUILD)/gw:
	mkdir -p $@

clean:
	$(RM) -r $(BUILD)

.PHONY:	all unit e2e clean
