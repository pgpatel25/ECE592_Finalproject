#include <linux/module.h>
#include <linux/export-internal.h>
#include <linux/compiler.h>

MODULE_INFO(name, KBUILD_MODNAME);

__visible struct module __this_module
__section(".gnu.linkonce.this_module") = {
	.name = KBUILD_MODNAME,
	.init = init_module,
#ifdef CONFIG_MODULE_UNLOAD
	.exit = cleanup_module,
#endif
	.arch = MODULE_ARCH_INIT,
};



static const struct modversion_info ____versions[]
__used __section("__versions") = {
	{ 0xc3915f13, "anon_inode_getfile" },
	{ 0x88db9f48, "__check_object_size" },
	{ 0xbb11be93, "vfio_pci_core_enable" },
	{ 0x7696f8c7, "__list_add_valid_or_report" },
	{ 0xf4a6c741, "vfio_pci_core_write" },
	{ 0x13c49cc2, "_copy_from_user" },
	{ 0x91409edf, "vfio_iommufd_physical_unbind" },
	{ 0x7fb968ab, "vfio_iommufd_physical_bind" },
	{ 0x4427dd69, "dlb2_lm_pause_device" },
	{ 0xee368658, "vfio_pci_core_mmap" },
	{ 0xd82f397f, "vfio_pci_core_init_dev" },
	{ 0x96fe4c85, "__pci_register_driver" },
	{ 0x8af90d6b, "__dynamic_dev_dbg" },
	{ 0xbffc9884, "pci_unregister_driver" },
	{ 0xbdfb6dbb, "__fentry__" },
	{ 0x122c3a7e, "_printk" },
	{ 0xdc50aae2, "__ref_stack_chk_guard" },
	{ 0xf0fdf6cb, "__stack_chk_fail" },
	{ 0xd9078285, "vfio_pci_core_register_device" },
	{ 0x27928454, "put_device" },
	{ 0xf1efcc6b, "vfio_pci_core_unregister_device" },
	{ 0x6b25906c, "_dev_info" },
	{ 0xc480f8a4, "pci_iov_vf_id" },
	{ 0xa3558f60, "vfio_pci_core_request" },
	{ 0x7d684187, "fput" },
	{ 0x99caa0d4, "_dev_err" },
	{ 0xb1a9e94b, "vfio_iommufd_physical_detach_ioas" },
	{ 0xfe29c02f, "vfio_pci_core_release_dev" },
	{ 0x4dfa8d4b, "mutex_lock" },
	{ 0x950eb34e, "__list_del_entry_valid_or_report" },
	{ 0xcefb0c9f, "__mutex_init" },
	{ 0x5d41b638, "vfio_pci_core_read" },
	{ 0x7b5c10eb, "vfio_iommufd_physical_attach_ioas" },
	{ 0x3ddf0757, "vfio_pci_core_ioctl" },
	{ 0xfb578fc5, "memset" },
	{ 0x5b987c99, "_dev_warn" },
	{ 0x5b8239ca, "__x86_return_thunk" },
	{ 0x6b10bee1, "_copy_to_user" },
	{ 0x6e2baf3a, "vfio_mig_get_next_state" },
	{ 0x999e8297, "vfree" },
	{ 0x3213f038, "mutex_unlock" },
	{ 0x38a53d6b, "vfio_pci_core_match_token_uuid" },
	{ 0xee6e6566, "vfio_pci_core_aer_err_detected" },
	{ 0xa6e36705, "vzalloc_noprof" },
	{ 0x1c303cee, "validate_usercopy_range" },
	{ 0x56470118, "__warn_printk" },
	{ 0x9be1af4b, "stream_open" },
	{ 0x359f571a, "vfio_pci_core_close_device" },
	{ 0x7e32905d, "dlb2_lm_restore_device" },
	{ 0x82d655ea, "vfio_pci_core_finish_enable" },
	{ 0xde12fe06, "vfio_pci_core_match" },
	{ 0xe85dce54, "_vfio_alloc_device" },
	{ 0xf494c6cb, "dlb2_handle_migration_cmds" },
	{ 0xb47dfe48, "module_layout" },
};

MODULE_INFO(depends, "vfio-pci-core,vfio,dlb2");

MODULE_ALIAS("vfio_pci:v00008086d00002711sv*sd*bc*sc*i*");
MODULE_ALIAS("vfio_pci:v00008086d00002715sv*sd*bc*sc*i*");

MODULE_INFO(srcversion, "D2D243148A3CA68B961F74C");
