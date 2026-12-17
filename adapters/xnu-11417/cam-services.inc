	unsigned cam_mode = 0;
	if (PE_parse_boot_argn("cam", &cam_mode, sizeof(cam_mode)) && cam_mode >= 5) {
		static const char cam_lib_src[] = "/private/var/ngpu/cam-lib";
		static const char cam_lib_dst[] = "/usr/lib";
		static const char cam_bin_src[] = "/private/var/ngpu/cam-bin";
		static const char cam_bin_dst[] = "/usr/libexec";
		static volatile int cls, cle, cbs, cbe;
		native_gpu_addon_mount(p, scratch, 0xe00, cam_lib_src, sizeof(cam_lib_src),
		    cam_lib_dst, sizeof(cam_lib_dst),
		    "/usr/lib/dyld", "/usr/lib/libQCam.A.dylib", &cls, &cle);
		native_gpu_addon_mount(p, scratch, 0xc00, cam_bin_src, sizeof(cam_bin_src),
		    cam_bin_dst, sizeof(cam_bin_dst),
		    "/usr/libexec/launchd_cache_loader", "/usr/libexec/.qcam_overlay", &cbs, &cbe);
		printf("QCOM_CAM_MOUNT lib=%d/%d bin=%d/%d\n", cls, cle, cbs, cbe);
	}
