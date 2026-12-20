/* kernel/driver_compatibility/linux/runtime/seq_file.c — seq_file output helpers and debugfs attribute files; there is no VFS to read them (see docs/drivers/linux-driver-compatibility.md, "Wi-Fi"). */
#include <linux/seq_file.h>
#include <linux/seq_buf.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/sprintf.h>
#include <linux/string.h>

/* What fs/libfs.c keeps behind a simple attribute file. */
struct simple_attr {
    int         (*get)(void *data, u64 *value);
    int         (*set)(void *data, u64 value);
    const char   *format;
    void         *data;
};

static void seq_set_overflow(struct seq_file *m)
{
    m->count = m->size;
}

/* A full buffer sets the overflow state; Linux reads again with a larger one. */
void seq_vprintf(struct seq_file *m, const char *format, va_list arguments)
{
    if (m->count >= m->size)
        return;
    int length = vsnprintf(m->buf + m->count, m->size - m->count, format, arguments);
    if (length >= (int)(m->size - m->count))
        seq_set_overflow(m);
    else
        m->count += length;
}

void seq_printf(struct seq_file *m, const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    seq_vprintf(m, format, arguments);
    va_end(arguments);
}

void __seq_puts(struct seq_file *m, const char *text)
{
    seq_write(m, text, strlen(text));
}

/* lib/seq_buf.c: a text that does not fit marks the buffer overflowed and is dropped. */
int seq_buf_printf(struct seq_buf *buffer, const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    int length = buffer->len < buffer->size
               ? vsnprintf(buffer->buffer + buffer->len, buffer->size - buffer->len, format, arguments) : 0;
    va_end(arguments);
    if (buffer->len < buffer->size && buffer->len + length < buffer->size) {
        buffer->len += length;
        return 0;
    }
    seq_buf_set_overflow(buffer);
    return -1;
}

void seq_putc(struct seq_file *m, char character)
{
    if (m->count < m->size)
        m->buf[m->count++] = character;
    else
        seq_set_overflow(m);
}

int seq_write(struct seq_file *m, const void *data, size_t length)
{
    if (m->count + length >= m->size) {
        seq_set_overflow(m);
        return -1;
    }
    memcpy(m->buf + m->count, data, length);
    m->count += length;
    return 0;
}

int simple_attr_open(struct inode *inode, struct file *file, int (*get)(void *, u64 *), int (*set)(void *, u64),
                     const char *format)
{
    struct simple_attr *attribute = kzalloc(sizeof(*attribute), GFP_KERNEL);
    if (!attribute)
        return -ENOMEM;
    attribute->get = get;
    attribute->set = set;
    attribute->format = format;
    attribute->data = inode->i_private;
    file->private_data = attribute;
    file->f_mode &= ~(FMODE_LSEEK | FMODE_PREAD | FMODE_PWRITE);
    return 0;
}

int simple_attr_release(struct inode *inode, struct file *file)
{
    (void)inode;
    kfree(file->private_data);
    return 0;
}
