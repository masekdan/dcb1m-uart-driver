#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/delay.h>
#include <linux/sched.h>
#include <linux/cdev.h>
#include <linux/tty.h>
#include <linux/tty_driver.h>

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("DCB1M Driver");
MODULE_AUTHOR("Daniel Masek");

#define DEVICE_NAME "ttyDCB1M"

/*
[root@workstation ~]# ls -l /dev/ttyUSB0
crw-rw---- 1 root uucp 188, 0  1. lis 17.28 /dev/ttyUSB0
*/
#define TARGET_TTY_DEV MKDEV(188, 0)

// new device variables
static dev_t dev_num;
static struct class *dev_class;
static struct cdev my_cdev; // new device

// where will be messages redirected
static struct tty_struct *target_tty = NULL;

// set DTR to 1
static int set_hdc_high(struct tty_struct *tty)
{
    int status;

    if (!tty || !tty->ops->tiocmget || !tty->ops->tiocmset)
        return -EINVAL;

    status = tty->ops->tiocmget(tty);
    if (status < 0)
        return status;


    status |= TIOCM_DTR;
    tty->ops->tiocmset(tty, TIOCM_DTR, 0);

    pr_info("DCB1M: HDC set to 1\n");
    msleep(50);

    return status;
}

// set DTR to 0
static int set_hdc_low(struct tty_struct *tty)
{

    int status;
    if (!target_tty || !target_tty->ops->tiocmget || !target_tty->ops->tiocmset)
        return -EINVAL;

    status = target_tty->ops->tiocmget(tty);
    if (status < 0)
        return status;

    status |= TIOCM_DTR;
    target_tty->ops->tiocmset(target_tty, 0, TIOCM_DTR);

    msleep(50);
    pr_info("DCB1M: HDC set to 0\n");
    return status;
}

// send bytes to device
static int tty_send_data(struct tty_struct *tty, const char *buf, size_t len)
{
    if (!tty || !tty->ops->write)
        return -EINVAL;

    if (tty->ops->flush_chars)
        tty->ops->flush_chars(tty);

    return tty->ops->write(tty, buf, len);
}

static int set_register(char reg, char value)
{
    set_hdc_high(target_tty);

    //target_tty->ops->write(target_tty, value, 3);

    set_hdc_low(target_tty);

    return 0;
}

static int get_register(char reg)
{
    return 0;
}


static int init_uart(void)
{
    struct ktermios tos;

    target_tty = tty_kopen_exclusive(TARGET_TTY_DEV); // opens uart device

    if (IS_ERR(target_tty))
    {
        pr_err("DCB1M: Cannot open destination port\n");
        return PTR_ERR(target_tty);
    }

    tos = target_tty->termios;

    tos.c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    tos.c_oflag &= ~OPOST;
    tos.c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    tos.c_cflag &= ~(CSIZE | PARENB | CSTOPB | CRTSCTS);
    tos.c_cflag |= (CS8 | CLOCAL | CREAD);

    tty_encode_baud_rate(target_tty, 115200, 115200);

    tos.c_cc[VMIN] = 0;
    tos.c_cc[VTIME] = 20;

    target_tty->termios = tos;

    if (target_tty->ops->set_termios)
        target_tty->ops->set_termios(target_tty, &tos);

    int ret;

    set_hdc_low(target_tty);
    {
        uint8_t learn = 0xF5;
        ret = tty_send_data(target_tty, (char *)&learn, 1);
        pr_info("DCB1M: Odeslán learn bajt 0xF5, výsledek: %d\n", ret);
    }

    // set freq
    set_hdc_high(target_tty);

    {
        char freq_set[3] = {0xF5, 0x02, 0xB5};
        ret = target_tty->ops->write(target_tty, freq_set, 3);
        pr_info("DCB1M: Freq set to 23.1 MHz\n");
    }

    set_hdc_low(target_tty);

    msleep(50);

    return 0;
}

static int dcb1m_open(struct inode *inodep, struct file *filep)
{
    return 0;
}

static int dcb1m_release(struct inode *inodep, struct file *filep)
{
    return 0;
}



static ssize_t dcb1m_write(struct file *filep, const char __user *buffer, size_t len, loff_t *offset)
{
    char *kernel_buf;
    int ret;

    if (!target_tty)
        return -EIO;

    kernel_buf = kmalloc(len, GFP_KERNEL);
    if (!kernel_buf)
        return -ENOMEM;

    if (copy_from_user(kernel_buf, buffer, len))
    {
        kfree(kernel_buf);
        return -EFAULT;
    }

    ret = tty_send_data(target_tty, kernel_buf, len);
    kfree(kernel_buf);

    pr_info("DCB1M: Data sent %d bytes\n",ret);
    return (ret < 0) ? ret : len;
}

static long dcb1m_ioctl(struct file *filep, unsigned int request, unsigned long status)
{
    return 0;
}

static ssize_t dcb1m_read(struct file * filep, char * buf, size_t len, loff_t * offset)
{
    return 0;
}

static struct file_operations fops = {
    .owner = THIS_MODULE,
    .open = dcb1m_open,
    .release = dcb1m_release,
    .write = dcb1m_write,
    .read = dcb1m_read,
    .unlocked_ioctl = dcb1m_ioctl,
};

static int __init dcb1m_init(void)
{

    if (alloc_chrdev_region(&dev_num, 0, 1, DEVICE_NAME) < 0)
    {
        pr_err("DCB1M: Error with region alocation\n");
        return -1;
    }

    cdev_init(&my_cdev, &fops);
    if (cdev_add(&my_cdev, dev_num, 1) < 0)
    {
        pr_err("DCB1M: Error withing cdeb_add\n");
        unregister_chrdev_region(dev_num, 1);
        return -1;
    }

    dev_class = class_create("my_class");
    if (IS_ERR(dev_class))
    {
        pr_err("DCB1M: Error with class creation\n");
        cdev_del(&my_cdev);
        unregister_chrdev_region(dev_num, 1);
        return PTR_ERR(dev_class);
    }

    if (IS_ERR(device_create(dev_class, NULL, dev_num, NULL, DEVICE_NAME)))
    {
        pr_err("DCB1M: Error unable to create device\n");
        class_destroy(dev_class);
        cdev_del(&my_cdev);
        unregister_chrdev_region(dev_num, 1);
        return -1;
    }

    if (init_uart() < 0)
    {
        pr_err("DCB1M: Failed to initialize UART\n");
        device_destroy(dev_class, dev_num);
        class_destroy(dev_class);
        cdev_del(&my_cdev);
        unregister_chrdev_region(dev_num, 1);
        return -EIO;
    }

    pr_info("DCB1M: Module loaded, /dev/ttyDCB1M created\n");

    return 0;
}

static void __exit dcb1m_exit(void)
{
    if (target_tty && !IS_ERR(target_tty))
    {
        tty_kclose(target_tty);
    }

    device_destroy(dev_class, dev_num);
    class_destroy(dev_class);
    cdev_del(&my_cdev);
    unregister_chrdev_region(dev_num, 1);
    pr_info("DCB1M: Module unloaded\n");
}

module_init(dcb1m_init);
module_exit(dcb1m_exit);
