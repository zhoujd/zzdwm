#!/bin/bash

INTERFACE="${INF:-enp0s8}"

# Ensure the script runs with root privileges
if [ "$EUID" -ne 0 ]; then
  echo "Please run this script with sudo (e.g., sudo $0)"
  exit 1
fi

echo "Bringing up interface $INTERFACE..."
ip link set "$INTERFACE" up

echo "Requesting IP address via DHCP for $INTERFACE..."
dhclient -v "$INTERFACE"

echo "Done! Current IP configuration:"
ip -4 addr show "$INTERFACE"
