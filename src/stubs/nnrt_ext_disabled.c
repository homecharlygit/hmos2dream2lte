/* Empty stand-in for libneural_network_runtime_ext.so (Huawei's Kirin NPU plugin for NNRt).
 * libneural_network_core dlopen()s the plugin and looks up its entry points; with none exported it reports no
 * NPU device and MindSpore Lite runs models on the CPU. The real plugin (libhiai_adapter) uses ARMv8.2 FP16
 * instructions that the Exynos 8895 cannot run (SIGILL in the wallpaper picker's depth model). */
int nnrt_ext_disabled_on_dream2lte;
