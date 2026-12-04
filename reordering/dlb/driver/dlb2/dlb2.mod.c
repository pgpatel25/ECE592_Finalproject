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

KSYMTAB_FUNC(dlb2_lm_pause_device, "", "");
KSYMTAB_FUNC(dlb2_lm_restore_device, "", "");
KSYMTAB_FUNC(dlb2_handle_migration_cmds, "", "");
KSYMTAB_FUNC(dlb2_open, "", "");
KSYMTAB_FUNC(dlb2_close, "", "");
KSYMTAB_FUNC(dlb2_get_num_resources, "", "");
KSYMTAB_FUNC(dlb2_create_sched_domain, "", "");
KSYMTAB_FUNC(dlb2_attach_sched_domain, "", "");
KSYMTAB_FUNC(dlb2_detach_sched_domain, "", "");
KSYMTAB_FUNC(dlb2_create_ldb_credit_pool, "", "");
KSYMTAB_FUNC(dlb2_create_dir_credit_pool, "", "");
KSYMTAB_FUNC(dlb2_create_ldb_queue, "", "");
KSYMTAB_FUNC(dlb2_create_dir_queue, "", "");
KSYMTAB_FUNC(dlb2_create_ldb_port, "", "");
KSYMTAB_FUNC(dlb2_create_dir_port, "", "");
KSYMTAB_FUNC(dlb2_attach_ldb_port, "", "");
KSYMTAB_FUNC(dlb2_attach_dir_port, "", "");
KSYMTAB_FUNC(dlb2_detach_port, "", "");
KSYMTAB_FUNC(dlb2_link_queue, "", "");
KSYMTAB_FUNC(dlb2_unlink_queue, "", "");
KSYMTAB_FUNC(dlb2_enable_port, "", "");
KSYMTAB_FUNC(dlb2_disable_port, "", "");
KSYMTAB_FUNC(dlb2_start_sched_domain, "", "");
KSYMTAB_FUNC(dlb2_reset_sched_domain, "", "");
KSYMTAB_FUNC(dlb2_launch_domain_alert_thread, "", "");
KSYMTAB_FUNC(dlb2_send, "", "");
KSYMTAB_FUNC(dlb2_release, "", "");
KSYMTAB_FUNC(dlb2_forward, "", "");
KSYMTAB_FUNC(dlb2_pop_cq, "", "");
KSYMTAB_FUNC(dlb2_recv, "", "");
KSYMTAB_FUNC(dlb2_recv_no_pop, "", "");

SYMBOL_CRC(dlb2_lm_pause_device, 0x4427dd69, "");
SYMBOL_CRC(dlb2_lm_restore_device, 0x7e32905d, "");
SYMBOL_CRC(dlb2_handle_migration_cmds, 0xf494c6cb, "");
SYMBOL_CRC(dlb2_open, 0x9a636379, "");
SYMBOL_CRC(dlb2_close, 0xd8cfe6f9, "");
SYMBOL_CRC(dlb2_get_num_resources, 0x3278c52b, "");
SYMBOL_CRC(dlb2_create_sched_domain, 0x6042be81, "");
SYMBOL_CRC(dlb2_attach_sched_domain, 0x9538033e, "");
SYMBOL_CRC(dlb2_detach_sched_domain, 0x2b0fced3, "");
SYMBOL_CRC(dlb2_create_ldb_credit_pool, 0xa23e4ce1, "");
SYMBOL_CRC(dlb2_create_dir_credit_pool, 0x84079f8e, "");
SYMBOL_CRC(dlb2_create_ldb_queue, 0x811b62c2, "");
SYMBOL_CRC(dlb2_create_dir_queue, 0x484aa6c0, "");
SYMBOL_CRC(dlb2_create_ldb_port, 0x4992abea, "");
SYMBOL_CRC(dlb2_create_dir_port, 0x18da41d8, "");
SYMBOL_CRC(dlb2_attach_ldb_port, 0xe86b2ce5, "");
SYMBOL_CRC(dlb2_attach_dir_port, 0x175f948c, "");
SYMBOL_CRC(dlb2_detach_port, 0x3a17c364, "");
SYMBOL_CRC(dlb2_link_queue, 0xc0e48ff7, "");
SYMBOL_CRC(dlb2_unlink_queue, 0x1328cb4d, "");
SYMBOL_CRC(dlb2_enable_port, 0xa31fd3fc, "");
SYMBOL_CRC(dlb2_disable_port, 0xcd0df848, "");
SYMBOL_CRC(dlb2_start_sched_domain, 0xd7e092e9, "");
SYMBOL_CRC(dlb2_reset_sched_domain, 0x7249279d, "");
SYMBOL_CRC(dlb2_launch_domain_alert_thread, 0xeac3db32, "");
SYMBOL_CRC(dlb2_send, 0xc85d20e0, "");
SYMBOL_CRC(dlb2_release, 0x79987a1e, "");
SYMBOL_CRC(dlb2_forward, 0x83fc6e46, "");
SYMBOL_CRC(dlb2_pop_cq, 0x4cf39529, "");
SYMBOL_CRC(dlb2_recv, 0x17d4b492, "");
SYMBOL_CRC(dlb2_recv_no_pop, 0x14ad7d2c, "");

static const struct modversion_info ____versions[]
__used __section("__versions") = {
	{ 0xb5fbab1a, "pci_disable_pasid" },
	{ 0x993a4357, "pci_save_state" },
	{ 0xc1514a3b, "free_irq" },
	{ 0xe7a02573, "ida_alloc_range" },
	{ 0xa78af5f3, "ioread32" },
	{ 0x1ae68f9c, "try_module_get" },
	{ 0xe3ec2f2b, "alloc_chrdev_region" },
	{ 0x88db9f48, "__check_object_size" },
	{ 0x5754d586, "alloc_anon_inode" },
	{ 0x7696f8c7, "__list_add_valid_or_report" },
	{ 0x0dfa9802, "param_ops_uint" },
	{ 0x13c49cc2, "_copy_from_user" },
	{ 0x1b18850c, "pci_msix_vec_count" },
	{ 0xefb6b0a0, "devm_kmalloc" },
	{ 0x33040277, "pci_enable_device" },
	{ 0xc60d0620, "__num_online_cpus" },
	{ 0x8d522714, "__rcu_read_lock" },
	{ 0x4a453f53, "iowrite32" },
	{ 0x6a5cc518, "__kmalloc_noprof" },
	{ 0x92c4547f, "pci_iomap" },
	{ 0x941f2aaa, "eventfd_ctx_put" },
	{ 0x31542158, "pci_alloc_irq_vectors" },
	{ 0x656e4a6e, "snprintf" },
	{ 0xa6257a2f, "complete" },
	{ 0x9fab1c45, "pci_vfs_assigned" },
	{ 0xc5b6f236, "queue_work_on" },
	{ 0xb9fa412a, "devm_iounmap" },
	{ 0x8810754a, "_find_first_bit" },
	{ 0x21ea5251, "__bitmap_weight" },
	{ 0x92540fbf, "finish_wait" },
	{ 0x4492f9ee, "class_destroy" },
	{ 0x96848186, "scnprintf" },
	{ 0xf474c21c, "bitmap_print_to_pagebuf" },
	{ 0x96fe4c85, "__pci_register_driver" },
	{ 0x533938d3, "pci_num_vf" },
	{ 0x22bbee38, "fd_install" },
	{ 0x8f7c21e9, "pci_request_regions" },
	{ 0x69acdf38, "memcpy" },
	{ 0xcc9aa9c3, "unmap_mapping_range" },
	{ 0x6b0f4631, "ihold" },
	{ 0xac264570, "remap_pfn_range" },
	{ 0x3b6c41ea, "kstrtouint" },
	{ 0x037a0cba, "kfree" },
	{ 0x8e8416b9, "iput" },
	{ 0x50d9fed4, "kthread_complete_and_exit" },
	{ 0x892874ee, "device_remove_groups" },
	{ 0xdf5ece34, "devm_device_add_group" },
	{ 0xc3055d20, "usleep_range_state" },
	{ 0x8c26d495, "prepare_to_wait_event" },
	{ 0xe2964344, "__wake_up" },
	{ 0x4ee8337b, "pci_irq_vector" },
	{ 0xc608cb52, "get_device" },
	{ 0xb19a5453, "__per_cpu_offset" },
	{ 0x8af90d6b, "__dynamic_dev_dbg" },
	{ 0xba8fbd64, "_raw_spin_lock" },
	{ 0xbffc9884, "pci_unregister_driver" },
	{ 0xbdfb6dbb, "__fentry__" },
	{ 0x3f4547a7, "put_unused_fd" },
	{ 0x01060c7d, "wake_up_process" },
	{ 0x9ae47436, "_find_last_bit" },
	{ 0xe68c6cce, "devm_free_pages" },
	{ 0x65487097, "__x86_indirect_thunk_rax" },
	{ 0xae496515, "__cpuhp_state_remove_instance" },
	{ 0x122c3a7e, "_printk" },
	{ 0xdc50aae2, "__ref_stack_chk_guard" },
	{ 0xb29f6a64, "___ratelimit" },
	{ 0x8ddd8aad, "schedule_timeout" },
	{ 0x01000e51, "schedule" },
	{ 0x5b76f88e, "anon_inode_getfd" },
	{ 0xf0fdf6cb, "__stack_chk_fail" },
	{ 0x0296695f, "refcount_warn_saturate" },
	{ 0x27928454, "put_device" },
	{ 0x4129f5ee, "kernel_fpu_begin_mask" },
	{ 0x38722f80, "kernel_fpu_end" },
	{ 0x6383b27c, "__x86_indirect_thunk_rdx" },
	{ 0x6b25906c, "_dev_info" },
	{ 0xb4424d07, "module_put" },
	{ 0x7cd8d75e, "page_offset_base" },
	{ 0x615911d7, "__bitmap_set" },
	{ 0x6f6b1a44, "compat_ptr_ioctl" },
	{ 0x4c2db8a8, "perf_pmu_migrate_context" },
	{ 0x5aa86e7d, "cdev_add" },
	{ 0xa5ffbc70, "perf_pmu_register" },
	{ 0x041b5469, "__pci_reset_function_locked" },
	{ 0xfe487975, "init_wait_entry" },
	{ 0x98378a1d, "cc_mkdec" },
	{ 0x6e0c5506, "devm_kfree" },
	{ 0x99caa0d4, "_dev_err" },
	{ 0xb7c0f443, "sort" },
	{ 0xce8d101d, "__cpuhp_setup_state" },
	{ 0x6091797f, "synchronize_rcu" },
	{ 0x8c8569cb, "kstrtoint" },
	{ 0x92d5838e, "request_threaded_irq" },
	{ 0x2469810f, "__rcu_read_unlock" },
	{ 0x3d9d5b03, "device_create" },
	{ 0x7c173634, "__bitmap_complement" },
	{ 0x6e86c609, "class_create" },
	{ 0x4dfa8d4b, "mutex_lock" },
	{ 0xa0a36be7, "dma_alloc_attrs" },
	{ 0x670ecece, "__x86_indirect_thunk_rbx" },
	{ 0x06cbd770, "const_current_task" },
	{ 0xffb7c514, "ida_free" },
	{ 0xa03e6843, "__cpuhp_state_add_instance" },
	{ 0x531b604e, "__virt_addr_valid" },
	{ 0x4c9d28b0, "phys_base" },
	{ 0x6f184b1a, "perf_pmu_unregister" },
	{ 0x950eb34e, "__list_del_entry_valid_or_report" },
	{ 0xc917e655, "debug_smp_processor_id" },
	{ 0x53a1e8d9, "_find_next_bit" },
	{ 0xd67364f7, "eventfd_ctx_fdget" },
	{ 0x5a5a2271, "__cpu_online_mask" },
	{ 0x9339d51b, "sysfs_create_group" },
	{ 0x930ad3bd, "devm_get_free_pages" },
	{ 0xcefb0c9f, "__mutex_init" },
	{ 0x19dee613, "__fortify_panic" },
	{ 0x64127b67, "bitmap_find_next_zero_area_off" },
	{ 0x92aecd9f, "pci_iounmap" },
	{ 0xf9d953b0, "pci_restore_state" },
	{ 0xfb578fc5, "memset" },
	{ 0x5b987c99, "_dev_warn" },
	{ 0x5c3c7387, "kstrtoull" },
	{ 0xa084749a, "__bitmap_or" },
	{ 0x75079cb8, "pci_set_master" },
	{ 0x25974000, "wait_for_completion" },
	{ 0x5b8239ca, "__x86_return_thunk" },
	{ 0x017de3d5, "nr_cpu_ids" },
	{ 0x6b10bee1, "_copy_to_user" },
	{ 0xd9a5ea54, "__init_waitqueue_head" },
	{ 0x60f72fa8, "kthread_bind" },
	{ 0xfb384d37, "kasprintf" },
	{ 0xe2d5255a, "strcmp" },
	{ 0xdb4b7d5d, "kthread_create_on_node" },
	{ 0xc4c04af0, "dma_set_coherent_mask" },
	{ 0x2655b114, "init_pseudo" },
	{ 0x7bc596f9, "sysfs_remove_group" },
	{ 0x3c3ff9fd, "sprintf" },
	{ 0x922f45a6, "__bitmap_clear" },
	{ 0x56a0fd6f, "alloc_file_pseudo" },
	{ 0xd31d723f, "param_set_int" },
	{ 0x4854037e, "dma_free_attrs" },
	{ 0xb2304e12, "pm_runtime_allow" },
	{ 0x6091b333, "unregister_chrdev_region" },
	{ 0x442a7f96, "__pm_runtime_resume" },
	{ 0x85df9b6c, "strsep" },
	{ 0x3213f038, "mutex_unlock" },
	{ 0x79887e22, "param_ops_bool" },
	{ 0xa843805a, "get_unused_fd_flags" },
	{ 0x39aeb797, "cpu_info" },
	{ 0x920149f9, "pci_release_regions" },
	{ 0xeae3dfd6, "__const_udelay" },
	{ 0x4d5a8419, "device_destroy" },
	{ 0x1401fae8, "__kmalloc_cache_noprof" },
	{ 0xb43f9365, "ktime_get" },
	{ 0x1c303cee, "validate_usercopy_range" },
	{ 0x58bd33ec, "pci_disable_sriov" },
	{ 0xc07351b3, "__SCT__cond_resched" },
	{ 0xb38eaec0, "pci_disable_device" },
	{ 0xef45223d, "boot_cpu_data" },
	{ 0x861af443, "dma_set_mask" },
	{ 0x1022e7db, "devm_ioremap_wc" },
	{ 0x7fdfaf11, "simple_release_fs" },
	{ 0xc3f162d5, "device_add_groups" },
	{ 0x9b9620fa, "kill_anon_super" },
	{ 0x5a55ccbe, "__pm_runtime_suspend" },
	{ 0x46cf10eb, "cachemode2protval" },
	{ 0x7b1d1ab6, "param_get_int" },
	{ 0xb5b54b34, "_raw_spin_unlock" },
	{ 0x0c10e997, "eventfd_signal_mask" },
	{ 0x3bd4ec03, "pci_free_irq_vectors" },
	{ 0x2ef2bc56, "pci_enable_sriov" },
	{ 0xd5de1c0a, "__cpuhp_remove_state" },
	{ 0xf9a482f9, "msleep" },
	{ 0x8f572fb5, "cdev_init" },
	{ 0xe2c17b5d, "__SCT__might_resched" },
	{ 0x5b6ab0e8, "kmalloc_caches" },
	{ 0x62ffe8d8, "cdev_del" },
	{ 0xfcdcbe4b, "simple_pin_fs" },
	{ 0x2d3385d3, "system_wq" },
	{ 0xb47dfe48, "module_layout" },
};

MODULE_INFO(depends, "");

MODULE_ALIAS("pci:v00008086d00002710sv*sd*bc*sc*i*");
MODULE_ALIAS("pci:v00008086d00002711sv*sd*bc*sc*i*");
MODULE_ALIAS("pci:v00008086d00002714sv*sd*bc*sc*i*");
MODULE_ALIAS("pci:v00008086d00002715sv*sd*bc*sc*i*");

MODULE_INFO(srcversion, "40B1440B96676C804A779DA");
