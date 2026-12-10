# This file is part of the HörTech Open Master Hearing Aid (openMHA)
# Copyright © 2013 2014 2016 2017 2018 2019 2020 2021 HörTech gGmbH
# Copyright © 2024 2026 Hörzentrum Oldenburg gGmbH
#
# openMHA is free software: you can redistribute it and/or modify
# it under the terms of the GNU Affero General Public License as published by
# the Free Software Foundation, version 3 of the License.
#
# openMHA is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU Affero General Public License, version 3 for more details.
#
# You should have received a copy of the GNU Affero General Public License, 
# version 3 along with openMHA.  If not, see <http://www.gnu.org/licenses/>.

include ../../config.mk
include ../../magic.mk

libmha = lib$(MHATOOLBOX_NAME)

# For historical reasons, FFTW2 objects are compiled into libmha/libopenmha.
# To link against the system's FFTW2 shared library instead, set environment
# variable USE_SYSTEM_FFTW2 to yes.
USE_SYSTEM_FFTW2 ?= no


TARGETS=$(libmha)$(DYNAMIC_LIB_EXT)

include ../../rules.mk
-include ./private.mk

OBJECTS = \
	mha_parser.o mha_error.o mha_errno.o \
	mha_profiling.o mha_signal.o mha_algo_comm.o \
	mha_filter.o complex_filter.o mha_tablelookup.o mha_fftfb.o \
	mha_events.o mha_os.o \
	mhasndfile.o \
	mha_multisrc.o \
	mhapluginloader.o \
	mha_windowparser.o \
	speechnoise.o \
	auditory_profile.o \
	gaintable.o \
	dc_afterburn.o \
	windowselector.o \
	mha_fifo.o \
	pluginbrowser.o \
	mha_utils.o \
	mha_git_commit_hash.o \

# Compile git commit hash into libopenmha.
CXXFLAGS += $(GITCOMMITHASHCFLAGS)

LDFLAGS += -L../../external_libs/$(PLATFORM_CC)/lib



ifeq "$(PLATFORM)" "linux"
LDLIBS += -ldl -lpthread -lsndfile

else ifeq "$(PLATFORM)" "QNX"
# dlopen and pthreads are in libc on QNX; -lsocket comes from config.mk.
LDLIBS += -lsndfile

else # not linux
ifeq "$(PLATFORM)" "Darwin" # Mac
LDLIBS += -lsndfile

ifeq "$(findstring arm, $(ARCH))" "arm"
CXXFLAGS += -DOPENMHA_APPLE_ARM
else ifeq "$(findstring aarch64, $(ARCH))" "aarch64"
CXXFLAGS += -DOPENMHA_APPLE_ARM
endif # ARM Macs

else # Not linux, not Mac, so Windows
LDLIBS += -lsndfile -lws2_32

endif # end of (if Mac else Windows)

endif # end of (if linux else not linux)



ifeq "$(USE_SYSTEM_FFTW2)" "yes"
LDLIBS += -lsfftw -lsrfftw
else
FFTW_LIB = ../../external_libs/$(PLATFORM_CC)/lib/libsfftw.a
RFFTW_LIB = ../../external_libs/$(PLATFORM_CC)/lib/libsrfftw.a
MHA_FFTW_OBJECTS = $(shell ar t $(FFTW_LIB) | grep -v _.SYMDEF)
MHA_RFFTW_OBJECTS = $(shell ar t $(RFFTW_LIB) | grep -v _.SYMDEF)

OBJECTS += $(MHA_FFTW_OBJECTS) $(MHA_RFFTW_OBJECTS)
endif

$(BUILD_DIR)/$(libmha)$(DYNAMIC_LIB_EXT): $(OBJECTS:%.o=$(BUILD_DIR)/%.o)

ifeq "MinGW" "$(PLATFORM)"
LDLIBS += -Wl,--out-implib,$(basename $@).a
endif

ifneq "$(USE_SYSTEM_FFTW2)" "yes"
$(MHA_FFTW_OBJECTS:%.o=$(BUILD_DIR)/%.o): $(FFTW_LIB) $(BUILD_DIR)/.directory
	ar x $< $(notdir $@) && mv $(notdir $@) $@

$(MHA_RFFTW_OBJECTS:%.o=$(BUILD_DIR)/%.o): $(RFFTW_LIB) $(BUILD_DIR)/.directory
	ar x $< $(notdir $@) && mv $(notdir $@) $@
endif

ifneq "$(filter linux QNX,$(PLATFORM))" ""
FIND_LIBOPENMHA_RPATH = -Wl,-rpath=./$(BUILD_DIR)
endif
# Different rule than normal to build unit-test-runner in this
# directory: we do link against libopenmha, and we do not list the
# files under test on the compiler command line, because they are
# already in the lib and would duplicate all the classes. Make the lib
# an explicit dependency.
$(BUILD_DIR)/unit-test-runner: $(unit_tests_test_files) $(BUILD_DIR)/$(libmha)$(DYNAMIC_LIB_EXT)
	@echo dependencies = $^
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) --coverage -o $@ $(unit_tests_test_files) $(LDFLAGS) $(LDLIBS) $(BUILD_DIR)/$(libmha)$(DYNAMIC_LIB_EXT) -lgmock_main -lgmock -lgtest -lpthread

# Local Variables:
# coding: utf-8-unix
# End:
