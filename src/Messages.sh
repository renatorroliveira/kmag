#! /usr/bin/env bash
$EXTRACTRC *.rc >> rc.cpp
$XGETTEXT $(find . -name '*.cpp') -o $podir/kmag.pot
