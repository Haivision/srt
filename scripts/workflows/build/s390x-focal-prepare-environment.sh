#!/bin/bash

# Prepares a minimal ubuntu-core:s390x-focal image (no compiler, no tzdata).
# Must be run as root (as in the docker container).

export DEBIAN_FRONTEND=noninteractive
export TZ=Etc/UTC

set -o xtrace

apt-get -y update
apt-get -y install tzdata
apt-get -y install cmake g++ libssl-dev git
