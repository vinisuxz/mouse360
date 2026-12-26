cmake_minimum_required(VERSION 3.20)
project(mouse360 C)

add_library(mouse360 OBJECT main.c)
xsdk_add_plugin(mouse360 BASE 0x91440000)
