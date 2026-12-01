// M0：最小可加载模块，用来验证交叉编译和 insmod 链路是否通
//
// 验收：insmod 后 dmesg 能看到 "dms-hello: 加载了"，rmmod 后能看到 "卸载了"
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/utsname.h> /* init_uts_ns.name.release：内核版本字符串 */

static int __init hello_init(void)
{
	pr_info("dms-hello: 加载了，内核版本 %s\n", init_uts_ns.name.release);
	return 0;
}

static void __exit hello_exit(void)
{
	pr_info("dms-hello: 卸载了\n");
}

module_init(hello_init);
module_exit(hello_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("dms driver lab");
MODULE_DESCRIPTION("DMS driver lab: hello world");
MODULE_VERSION("0.1");