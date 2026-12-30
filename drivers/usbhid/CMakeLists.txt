# USB driver for murm-286
# Builds both TinyUSB Host HID and Device MSC; runtime config selects the role.
#
# SPDX-License-Identifier: MIT

add_library(usbhid INTERFACE)

target_sources(usbhid INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/hid_app.c
    ${CMAKE_CURRENT_LIST_DIR}/usbgamepad.c
    ${CMAKE_CURRENT_LIST_DIR}/xinput_host.c
    ${CMAKE_CURRENT_LIST_DIR}/usbxinput.c
    ${CMAKE_CURRENT_LIST_DIR}/usbkbd_wrapper.c
    ${CMAKE_CURRENT_LIST_DIR}/usbmouse_wrapper.c
    ${CMAKE_CURRENT_LIST_DIR}/usbserial.c
    ${CMAKE_CURRENT_LIST_DIR}/usbhost_guard.c
    ${CMAKE_CURRENT_LIST_DIR}/usbmsc_host.c
    ${CMAKE_CURRENT_LIST_DIR}/usbmsc_device.c
)

target_include_directories(usbhid INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
)

target_compile_definitions(usbhid INTERFACE
    USB_HID_ENABLED=1
)

target_link_libraries(usbhid INTERFACE
    tinyusb_host
    tinyusb_device
    tinyusb_board
)

# usbserial.c runs the bulk endpoints of the USB-UART bridge itself
target_link_options(usbhid INTERFACE
    LINKER:--wrap=hcd_edpt_open
    LINKER:--wrap=hcd_edpt_xfer
    LINKER:--wrap=hcd_event_handler
    # usbhost_guard.c: when an interrupt endpoint was armed
    LINKER:--wrap=hw_endpoint_xfer_start
)

message(STATUS "USB runtime roles enabled: HOST HID+CDC / DEVICE MSC")
