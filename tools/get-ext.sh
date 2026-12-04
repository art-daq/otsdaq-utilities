#!/bin/bash

if [ -z "$OTSDAQ_WEB_PATH" ] || ! [ -d "$OTSDAQ_WEB_PATH" ]; then
    echo "You must first set up your otsdaq environment! (OTSDAQ_WEB_PATH must point to the otsdaq-utilities-web WebGUI directory)"
    exit
fi

cd $OTSDAQ_WEB_PATH # web code lives in the otsdaq-utilities-web repo
curl -o ext-6.2.0-gpl.zip https://otsdaq.fnal.gov/downloads/ext-6.2.0-gpl.zip
unzip -o ext-6.2.0-gpl.zip
rm ext-6.2.0-gpl.zip
