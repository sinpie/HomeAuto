cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# Pure ESP-IDF firmware: transparent 2-port Ethernet bridge + packet monitor.
# Separate from HomePanel (Arduino). See README.md.
project(lancap_p4)
