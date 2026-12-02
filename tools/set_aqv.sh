#!/bin/sh
#

export BASEDIR=$(dirname $(readlink -f $0))
cd $BASEDIR
python3 io_aqv/aqv.py 1 $1 $2
cd -
