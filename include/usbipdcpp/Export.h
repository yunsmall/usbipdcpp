#pragma once

// 每个组件单独导出：同一套头文件会被编进多个动态库（core / USB/IP / device /
// libusb），若共用一个 *_EXPORTS 宏，core 的类型会在每个库里都按 dllexport
// 编译，符号重复导出到错误的 DLL。各组件只在自己的目标里定义对应的
// *_EXPORTS，其他目标与使用者编译时按 dllimport 处理。
//
// USBIPDCPP_API 保持为虚拟设备组件的导出宏（历史名字，避免大范围改头文件）。

#ifdef USBIPDCPP_STATIC
    #define USBIPDCPP_API
    #define USBIPDCPP_CORE_API
    #define USBIPDCPP_USBIP_API
    #define USBIPDCPP_LIBUSB_API
    #define USBIPDCPP_LOOPBACK_API
    #define USBIPDCPP_RAW_GADGET_API
    #define USBIPDCPP_DCD_API
    #define USBIPDCPP_USBREDIR_API
    #define USBIPDCPP_USBIP_LIBUSB_API
    #define USBIPDCPP_USBREDIR_LIBUSB_API
#elif defined(_WIN32) || defined(__CYGWIN__)
    #ifdef USBIPDCPP_EXPORTS
        #define USBIPDCPP_API __declspec(dllexport)
    #else
        #define USBIPDCPP_API __declspec(dllimport)
    #endif
    #ifdef USBIPDCPP_CORE_EXPORTS
        #define USBIPDCPP_CORE_API __declspec(dllexport)
    #else
        #define USBIPDCPP_CORE_API __declspec(dllimport)
    #endif
    #ifdef USBIPDCPP_USBIP_EXPORTS
        #define USBIPDCPP_USBIP_API __declspec(dllexport)
    #else
        #define USBIPDCPP_USBIP_API __declspec(dllimport)
    #endif
    #ifdef USBIPDCPP_LIBUSB_EXPORTS
        #define USBIPDCPP_LIBUSB_API __declspec(dllexport)
    #else
        #define USBIPDCPP_LIBUSB_API __declspec(dllimport)
    #endif
    #ifdef USBIPDCPP_LOOPBACK_EXPORTS
        #define USBIPDCPP_LOOPBACK_API __declspec(dllexport)
    #else
        #define USBIPDCPP_LOOPBACK_API __declspec(dllimport)
    #endif
    #ifdef USBIPDCPP_RAW_GADGET_EXPORTS
        #define USBIPDCPP_RAW_GADGET_API __declspec(dllexport)
    #else
        #define USBIPDCPP_RAW_GADGET_API __declspec(dllimport)
    #endif
    #ifdef USBIPDCPP_DCD_EXPORTS
        #define USBIPDCPP_DCD_API __declspec(dllexport)
    #else
        #define USBIPDCPP_DCD_API __declspec(dllimport)
    #endif
    #ifdef USBIPDCPP_USBREDIR_EXPORTS
        #define USBIPDCPP_USBREDIR_API __declspec(dllexport)
    #else
        #define USBIPDCPP_USBREDIR_API __declspec(dllimport)
    #endif
    #ifdef USBIPDCPP_USBIP_LIBUSB_EXPORTS
        #define USBIPDCPP_USBIP_LIBUSB_API __declspec(dllexport)
    #else
        #define USBIPDCPP_USBIP_LIBUSB_API __declspec(dllimport)
    #endif
    #ifdef USBIPDCPP_USBREDIR_LIBUSB_EXPORTS
        #define USBIPDCPP_USBREDIR_LIBUSB_API __declspec(dllexport)
    #else
        #define USBIPDCPP_USBREDIR_LIBUSB_API __declspec(dllimport)
    #endif
#else
    #define USBIPDCPP_API __attribute__((visibility("default")))
    #define USBIPDCPP_CORE_API __attribute__((visibility("default")))
    #define USBIPDCPP_USBIP_API __attribute__((visibility("default")))
    #define USBIPDCPP_LIBUSB_API __attribute__((visibility("default")))
    #define USBIPDCPP_LOOPBACK_API __attribute__((visibility("default")))
    #define USBIPDCPP_RAW_GADGET_API __attribute__((visibility("default")))
    #define USBIPDCPP_DCD_API __attribute__((visibility("default")))
    #define USBIPDCPP_USBREDIR_API __attribute__((visibility("default")))
    #define USBIPDCPP_USBIP_LIBUSB_API __attribute__((visibility("default")))
    #define USBIPDCPP_USBREDIR_LIBUSB_API __attribute__((visibility("default")))
#endif
