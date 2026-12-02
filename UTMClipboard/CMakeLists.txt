# UTM Clipboard: Mac OS 9 background-only app sharing the text clipboard with
# UTM over the .VirtioSerial driver (classicvirtio fork, device-console.c).
cmake_minimum_required(VERSION 3.9)
project(UTMClipboard C)
add_application(UTMClipboard UTMClipboard.c UTMClipboard.r CREATOR UTMc)
