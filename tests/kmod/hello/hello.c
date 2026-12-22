// SPDX-License-Identifier: GPL-2.0
/*
 * カーネルモジュールの試し (internal/backlog.md の「カーネルモジュール」)。カーネルの変数 (jiffies)、current、THIS_MODULE、
 * 静的な配列の添字、関数のポインタの初期値、モジュールの引数を使い、ローダーが扱うリロケーションの種類を一通り出す。
 * /proc/kmod_hello を読むと、それらを使った値を返す
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/jiffies.h>
#include <linux/sched.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>

static int count = 3;
module_param(count, int, 0444);

static const int table[] = {2, 3, 5, 7, 11, 13, 17, 19};

static int pick(int i)
{
	return table[i & 7];
}

static int (*const picker)(int) = pick;

static int hello_show(struct seq_file *m, void *v)
{
	int i, sum = 0;

	for (i = 0; i < count; i++)
		sum += picker(i);
	seq_printf(m, "hello sum=%d comm=%s module=%s\n", sum, current->comm, THIS_MODULE->name);
	return 0;
}

static int __init hello_init(void)
{
	if (!proc_create_single("kmod_hello", 0444, NULL, hello_show))
		return -ENOMEM;
	pr_info("kmod_hello: loaded (count=%d, jiffies=%lu)\n", count, jiffies);
	return 0;
}

static void __exit hello_exit(void)
{
	remove_proc_entry("kmod_hello", NULL);
	pr_info("kmod_hello: unloaded\n");
}

module_init(hello_init);
module_exit(hello_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("yadokari kernel module test");
