#!/bin/sh
echo "kernel: $(uname -r)"
echo "svm flags: $(grep -c svm /proc/cpuinfo)"
echo "vmx flags: $(grep -c vmx /proc/cpuinfo)"
echo "kvm module: $(lsmod | grep -c '^kvm')"
ls -l /dev/kvm 2>&1
echo "--- try to expose ---"
sudo modprobe kvm_amd 2>&1 | head -3
ls -l /dev/kvm 2>&1
