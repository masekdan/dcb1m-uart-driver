#include <linux/module.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/tty.h>
#include <linux/termios.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/jiffies.h>
#include <linux/uaccess.h>

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("DCB1M UART Driver");
MODULE_AUTHOR("Daniel Masek");

#define DEVICE_NAME "ttyDCB1M_U"

// params

static char* target_port = "/dev/ttyUSB0";
module_param(target_port,charp,0444);

static int baud_rate = 115200;
module_param(baud_rate,int,0444);

//static float frequency_init = 22.5;
//module_param(frequency_init,float,0444);

//Registers
#define REG_0 0x00
#define REG_1 0x01
#define REG_2 0x02
#define REG_3 0x03
#define REG_4 0x04
#define REG_5 0x05
#define REG_6 0x06
#define REG_3C 0x3C
#define REG_3D 0x3D
#define REG_3E 0x3E
#define REG_7 0x07
#define REG_8 0x08

// read only register
#define REG_59 0x59
#define REG_5A 0x5A
#define REG_5B 0x5B
#define REG_5C 0x5C
#define REG_5D 0x5D
#define REG_5E 0x5E

// new device variables
static dev_t dev_num;
static struct class *dev_class;
static struct cdev my_cdev; // new device


// file, semaphore and baud rate
struct dcb1m_ctx {
	struct file *tty_f;
	struct mutex lock;
    int baud;
};

// extract tty from file
// file
struct dcb1m_tty_file_private {
	struct tty_struct *tty;
	struct file *file;
	struct list_head list;
};

static struct tty_struct* extract_tty(struct dcb1m_ctx* ctx)
{
    struct dcb1m_tty_file_private *priv = ctx->tty_f->private_data;
    
    return priv ? priv->tty : NULL;
}


// set DTR
static int set_hdc(struct tty_struct *tty, int status)
{

    if (!tty || !tty->ops->tiocmget || !tty->ops->tiocmset)
        return -EINVAL;

    if (status)
    {
        tty->ops->tiocmset(tty, TIOCM_DTR, 0);
    }
    else if (!status)
    {
        tty->ops->tiocmset(tty, 0, TIOCM_DTR);
    }
    else {
        pr_err("DCB1M: Invalid DTR value.\n");
        return -EINVAL;
    }

    return status;
}

static void sync_nonblock(struct file *dst, struct file *src)
{
	dst->f_flags = (dst->f_flags & ~O_NONBLOCK) | (src->f_flags & O_NONBLOCK);
}


static ssize_t tty_send_data(struct dcb1m_ctx *ctx, const char *buf, size_t count)
{
	struct tty_struct *tty = extract_tty(ctx);
	size_t done = 0;
	ssize_t ret = 0;

	while (done < count) {
		loff_t pos = 0;

		ret = kernel_write(ctx->tty_f, buf + done, count - done, &pos);
		if (ret <= 0)
			break;
		done += ret;
	}

	if (done && tty)
		tty_wait_until_sent(tty, msecs_to_jiffies(500));

	pr_info("DCB1M: Data sent: %zu bytes\n", done);
	return done ? (ssize_t)done : ret;
}

static ssize_t tty_read_data(struct dcb1m_ctx *ctx, const char *buf, size_t count)
{
    ssize_t ret;
    loff_t pos = 0;

    ret = kernel_read(ctx->tty_f, buf, count, &pos);
    
    return ret;

}

static int set_register(struct dcb1m_ctx *ctx,unsigned char reg, char value)
{

    struct tty_struct *tty = extract_tty(ctx);

    set_hdc(tty,1);

    char reg_seq[3] = {0xF5,reg,value};
    tty_send_data(ctx,reg_seq,3);

    set_hdc(tty,0);

    pr_info("DCB1M: Register 0x%x set to 0x%x\n",reg,value);

    return 0;
}

static unsigned char get_register(struct dcb1m_ctx *ctx, char reg)
{
    struct tty_struct *tty = extract_tty(ctx);

    unsigned long value;

    set_hdc(tty,1);

    unsigned char cmd[2] = {0xFD, reg};
    tty_send_data(ctx, cmd, 2);

    unsigned char response = 0;
    tty_read_data(ctx,&response,1);

    pr_info("DCB1M: REG value: %x",response);

    set_hdc(tty,0);

    return response;
}

static void set_frequency(struct dcb1m_ctx *ctx, float value)
{

}

static float get_frequency(struct dcb1m_ctx *ctx)
{
    unsigned char value = get_register(ctx,REG_2);
    // uint8_t val = (uint8_t)((freq - 5) * 10);
    float freq = ((value / 10) + 5);
    //pr_info("DCB1M: Freq %f\n",freq);
    return freq;
}

static int set_baud_rate(struct dcb1m_ctx *ctx, int  baudrate)
{
    struct ktermios tos;
    struct tty_struct *tty;

    tty = extract_tty(ctx);
    if (!tty)
    {
        pr_err("DCB1M: Failed to extract tty\n.");
        filp_close(ctx->tty_f, NULL);
        kfree(ctx);
        return -EINVAL;
    }

    down_read(&tty->termios_rwsem);
    tos = tty->termios;
    up_read(&tty->termios_rwsem);

    ctx->baud = baudrate;

    tos.c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    tos.c_oflag &= ~OPOST;
    tos.c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    tos.c_cflag &= ~(CSIZE | PARENB | CSTOPB | CRTSCTS);
    tos.c_cflag |= (CS8 | CLOCAL | CREAD);

    tos.c_cc[VMIN] = 0;
    tos.c_cc[VTIME] = 20;

    tty_termios_encode_baud_rate(&tos, ctx->baud, ctx->baud);

    tty_set_termios(tty, &tos);

    set_hdc(tty,0);

    int ret;
    uint8_t learn = 0xF5;
    ret = tty_send_data(ctx,(char*)&learn,1);

    return 0;
}



static int init_uart(struct inode* inode, struct file*file)
{
    struct ktermios tos;
    struct tty_struct *tty;
    struct dcb1m_ctx *ctx;

    ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
    if (!ctx)
    {
        pr_err("DCB1M: Failed to allocate context.\n");
        return -EINVAL;
    }

    mutex_init(&ctx->lock);


    ctx->tty_f = filp_open(target_port, O_RDWR | O_NOCTTY, 0);
    if (IS_ERR(ctx->tty_f))
    {
        pr_err("DCB1M: Failed to open %s\n",target_port);
        kfree(ctx);
        return -EINVAL;
    }

    set_baud_rate(ctx,baud_rate);

    file->private_data = ctx;

    set_register(ctx,REG_2,0xA0);
    pr_info("DCB1M: Freq set to 21 MHz\n");    

    return 0;
}

static int dcb1m_open(struct inode *inodep, struct file *filep)
{
    if (init_uart(inodep,filep) < 0)
    {
        pr_err("DCB1M: Failed to open port.\n");
        return -EIO;
    }

    pr_info("DCB1M: Opened port");
    return 0;
}



static int dcb1m_release(struct inode *inodep, struct file *filep)
{

    struct dcb1m_ctx *ctx = filep->private_data;

    filp_close(ctx->tty_f,NULL);
    mutex_destroy(&ctx->lock);
    kfree(ctx);
    pr_info("DCB1M: Port closed\n");
    return 0;
}



static ssize_t dcb1m_write(struct file *filep, const char __user *buffer, size_t len, loff_t *offset)
{
    struct dcb1m_ctx *ctx = filep->private_data;
    loff_t pos = 0;
    char* kbuf;
    ssize_t ret;
    
    if (!len)
    {
        return 0;
    }
    if (len > 256)
    {
        len = 256;
    }

    kbuf = kmalloc(len, GFP_KERNEL);
    if (!kbuf)
    {
        pr_err("DCB1M: Unable to allocate buffer.\n");
        return -ENOMEM;
    }
    if (copy_from_user(kbuf, buffer, len))
    {
        kfree(kbuf);
        pr_err("DCB1M: Failed to copy data to buffer.\n");
        return -EINVAL;      
    }

    mutex_lock(&ctx->lock);
    sync_nonblock(ctx->tty_f, filep);
    ret = tty_send_data(ctx,kbuf,len);
    mutex_unlock(&ctx->lock);

    kfree(kbuf);
    return ret;
}

static ssize_t dcb1m_read(struct file *filep, char __user *buffer, size_t len, loff_t *offset)
{
    struct dcb1m_ctx *ctx = filep->private_data;
    char *kbuf;
    ssize_t ret;

    if (!len)
    {
        return 0;
    }
    if (len > 256)
    {
        len = 256;
    }

    kbuf = kmalloc(len, GFP_KERNEL);
    if (!kbuf)
    {
        pr_err("DCB1M: Unable to allocate buffer.\n");
        return -ENOMEM;
    }

    sync_nonblock(ctx->tty_f, filep);
    ret = tty_read_data(ctx, kbuf, len);

    if (ret > 0 && copy_to_user(buffer,kbuf,ret))
    {
        ret = -EFAULT;
    }
    kfree(kbuf);
    return ret;
}


static long dcb1m_ioctl(struct file *filep, unsigned int request, unsigned long status)
{
    struct dcb1m_ctx* ctx = filep->private_data;
    struct tty_struct *tty = extract_tty(ctx);

    

    switch (request)
    {
    case 0: // set frequency
        
        float freq_i = /*(float)*/ status - 50;
        set_register(ctx,REG_2,(unsigned char)freq_i);
        //set_frequency(ctx,(float)status);
        break;
    
    case 1: // get frequency
        //long freq_o = (long) get_frequency(ctx);
        long freq_o = get_register(ctx,REG_2);
        put_user(freq_o, (long __user*)status);
        break;

    case 2: // set baud rate
        set_baud_rate(ctx,status);
        break;
    
    default:
        break;
    }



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

    
    pr_info("DCB1M: Module loaded, /dev/ttyDCB1M_U created\n");

    return 0;
}

static void __exit dcb1m_exit(void)
{

    device_destroy(dev_class, dev_num);
    class_destroy(dev_class);
    cdev_del(&my_cdev);
    unregister_chrdev_region(dev_num, 1);
    pr_info("DCB1M: Module unloaded\n");
}

module_init(dcb1m_init);
module_exit(dcb1m_exit);
