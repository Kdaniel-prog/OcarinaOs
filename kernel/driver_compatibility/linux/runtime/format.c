/* kernel/driver_compatibility/linux/runtime/format.c — printf-style formatting (vsnprintf and friends) for Linux code. */
#include <linux/kernel.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/ctype.h>
#include <linux/if_ether.h>

#define FLAG_LEFT_ALIGN  0x01
#define FLAG_ZERO_PAD    0x02
#define FLAG_PLUS        0x04
#define FLAG_SPACE       0x08
#define FLAG_ALTERNATE   0x10
#define NUMBER_DIGITS    24

struct output {
    char  *buffer;
    size_t size;
    size_t position;
};

struct conversion {
    unsigned int flags;
    int          width;
    int          precision;
};

static void output_character(struct output *output, char character)
{
    if (output->position + 1 < output->size)
        output->buffer[output->position] = character;
    output->position++;
}

static void output_padding(struct output *output, char character, int count)
{
    while (count-- > 0)
        output_character(output, character);
}

static void output_string(struct output *output, const char *text, const struct conversion *conversion)
{
    if (!text)
        text = "(null)";
    int length = (int)strnlen(text, conversion->precision >= 0 ? (size_t)conversion->precision : SIZE_MAX);
    if (!(conversion->flags & FLAG_LEFT_ALIGN))
        output_padding(output, ' ', conversion->width - length);
    for (int index = 0; index < length; index++)
        output_character(output, text[index]);
    if (conversion->flags & FLAG_LEFT_ALIGN)
        output_padding(output, ' ', conversion->width - length);
}

static void output_number(struct output *output, unsigned long long value, bool negative, unsigned int base,
                          bool uppercase, const struct conversion *conversion)
{
    const char *digits = uppercase ? "0123456789ABCDEF" : "0123456789abcdef";
    char reversed[NUMBER_DIGITS];
    int length = 0;
    do {
        reversed[length++] = digits[value % base];
        value /= base;
    } while (value);
    int precision_zeros = conversion->precision > length ? conversion->precision - length : 0;
    char sign = negative ? '-' : (conversion->flags & FLAG_PLUS) ? '+' : (conversion->flags & FLAG_SPACE) ? ' ' : 0;
    const char *prefix = (conversion->flags & FLAG_ALTERNATE) && base == 16 ? (uppercase ? "0X" : "0x") : "";
    int total = length + precision_zeros + (sign ? 1 : 0) + (int)strlen(prefix);
    bool zero_pad = (conversion->flags & FLAG_ZERO_PAD) && !(conversion->flags & FLAG_LEFT_ALIGN) &&
                    conversion->precision < 0;
    if (!zero_pad && !(conversion->flags & FLAG_LEFT_ALIGN))
        output_padding(output, ' ', conversion->width - total);
    if (sign)
        output_character(output, sign);
    for (const char *character = prefix; *character; character++)
        output_character(output, *character);
    if (zero_pad)
        output_padding(output, '0', conversion->width - total);
    output_padding(output, '0', precision_zeros);
    while (length)
        output_character(output, reversed[--length]);
    if (conversion->flags & FLAG_LEFT_ALIGN)
        output_padding(output, ' ', conversion->width - total);
}

static const char *parse_flags(const char *format, struct conversion *conversion)
{
    for (;; format++) {
        switch (*format) {
        case '-': conversion->flags |= FLAG_LEFT_ALIGN; break;
        case '0': conversion->flags |= FLAG_ZERO_PAD; break;
        case '+': conversion->flags |= FLAG_PLUS; break;
        case ' ': conversion->flags |= FLAG_SPACE; break;
        case '#': conversion->flags |= FLAG_ALTERNATE; break;
        default: return format;
        }
    }
}

static const char *parse_number(const char *format, int *value)
{
    *value = 0;
    while (*format >= '0' && *format <= '9')
        *value = *value * 10 + (*format++ - '0');
    return format;
}

static void output_pointer(struct output *output, const char **format, void *pointer, struct conversion *conversion)
{
    const char *extension = *format + 1;
    if (*extension == 'V') {
        const struct va_format *message = pointer;
        va_list arguments;
        va_copy(arguments, *message->va);
        char *remaining_buffer = output->position < output->size ? output->buffer + output->position : NULL;
        size_t remaining_size = output->position < output->size ? output->size - output->position : 0;
        output->position += vsnprintf(remaining_buffer, remaining_size, message->fmt, arguments);
        va_end(arguments);
        *format = extension;
        return;
    }
    if (*extension == 'M' && pointer) {
        const u8 *address = pointer;
        bool reversed = extension[1] == 'R';   // %pMR: Bluetooth addresses are stored little-endian
        struct conversion byte_conversion = { FLAG_ZERO_PAD, 2, -1 };
        for (int index = 0; index < ETH_ALEN; index++) {
            if (index)
                output_character(output, ':');
            output_number(output, address[reversed ? ETH_ALEN - 1 - index : index], false, 16, false, &byte_conversion);
        }
        *format = extension + reversed;
        return;
    }
    while ((*extension >= 'a' && *extension <= 'z') || (*extension >= 'A' && *extension <= 'Z'))
        extension++;
    *format = extension - 1;
    conversion->flags |= FLAG_ALTERNATE;
    output_number(output, (unsigned long)pointer, false, 16, false, conversion);
}

int vsnprintf(char *buffer, size_t size, const char *format, va_list arguments)
{
    struct output output = { buffer, size, 0 };
    for (; *format; format++) {
        if (*format != '%') {
            output_character(&output, *format);
            continue;
        }
        struct conversion conversion = { 0, 0, -1 };
        format = parse_flags(format + 1, &conversion);
        if (*format == '*') {
            conversion.width = va_arg(arguments, int);
            if (conversion.width < 0) {
                conversion.flags |= FLAG_LEFT_ALIGN;
                conversion.width = -conversion.width;
            }
            format++;
        } else {
            format = parse_number(format, &conversion.width);
        }
        if (*format == '.') {
            format++;
            if (*format == '*') {
                conversion.precision = va_arg(arguments, int);
                format++;
            } else {
                format = parse_number(format, &conversion.precision);
            }
        }
        int long_count = 0;
        bool size_type = false, short_type = false;
        for (;; format++) {
            if (*format == 'l') long_count++;
            else if (*format == 'z' || *format == 't' || *format == 'j') size_type = true;
            else if (*format == 'h') short_type = true;
            else break;
        }
        bool wide = long_count > 0 || size_type;
        switch (*format) {
        case 'd':
        case 'i': {
            long long value = wide ? va_arg(arguments, long long) : va_arg(arguments, int);
            if (short_type && !wide)
                value = (short)value;
            output_number(&output, value < 0 ? -(unsigned long long)value : (unsigned long long)value,
                          value < 0, 10, false, &conversion);
            break;
        }
        case 'u':
        case 'x':
        case 'X':
        case 'o': {
            unsigned long long value = wide ? va_arg(arguments, unsigned long long) : va_arg(arguments, unsigned int);
            if (short_type && !wide)
                value = (unsigned short)value;
            unsigned int base = *format == 'u' ? 10 : *format == 'o' ? 8 : 16;
            output_number(&output, value, false, base, *format == 'X', &conversion);
            break;
        }
        case 'c':
            output_character(&output, (char)va_arg(arguments, int));
            break;
        case 's':
            output_string(&output, va_arg(arguments, const char *), &conversion);
            break;
        case 'p':
            output_pointer(&output, &format, va_arg(arguments, void *), &conversion);
            break;
        case '%':
            output_character(&output, '%');
            break;
        default:
            output_character(&output, '%');
            if (!*format)
                format--;
            else
                output_character(&output, *format);
            break;
        }
    }
    if (size)
        buffer[output.position < size ? output.position : size - 1] = '\0';
    return (int)output.position;
}

int vscnprintf(char *buffer, size_t size, const char *format, va_list arguments)
{
    int length = vsnprintf(buffer, size, format, arguments);
    if (size == 0)
        return 0;
    return (size_t)length < size ? length : (int)size - 1;
}

int snprintf(char *buffer, size_t size, const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    int length = vsnprintf(buffer, size, format, arguments);
    va_end(arguments);
    return length;
}

int scnprintf(char *buffer, size_t size, const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    int length = vscnprintf(buffer, size, format, arguments);
    va_end(arguments);
    return length;
}

int sprintf(char *buffer, const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    int length = vsnprintf(buffer, INT_MAX, format, arguments);
    va_end(arguments);
    return length;
}

char *kvasprintf(gfp_t flags, const char *format, va_list arguments)
{
    va_list measuring;
    va_copy(measuring, arguments);
    int length = vsnprintf(NULL, 0, format, measuring);
    va_end(measuring);
    char *text = kmalloc(length + 1, flags);
    if (text)
        vsnprintf(text, length + 1, format, arguments);
    return text;
}

/* A constant format (or a bare "%s") gives back the constant string itself (kfree_const tells them apart). */
const char *kvasprintf_const(gfp_t flags, const char *format, va_list arguments)
{
    if (!strchr(format, '%'))
        return kstrdup_const(format, flags);
    if (!strcmp(format, "%s"))
        return kstrdup_const(va_arg(arguments, const char *), flags);
    return kvasprintf(flags, format, arguments);
}

int vsprintf(char *buffer, const char *format, va_list arguments)
{
    return vsnprintf(buffer, INT_MAX, format, arguments);
}

char *kasprintf(gfp_t flags, const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    char *text = kvasprintf(flags, format, arguments);
    va_end(arguments);
    return text;
}

static bool parse_digits(const char **input, unsigned int base, unsigned long *value)
{
    const char *position = *input;
    *value = 0;
    for (;; position++) {
        unsigned int digit = isdigit(*position) ? (unsigned int)(*position - '0')
                           : isxdigit(*position) ? (unsigned int)(tolower(*position) - 'a' + 10) : base;
        if (digit >= base)
            break;
        *value = *value * base + digit;
    }
    bool parsed = position != *input;
    *input = position;
    return parsed;
}

/* The conversions Linux code here parses with: literals, whitespace, %d, %u, %x and %n. */
int vsscanf(const char *input, const char *format, va_list arguments)
{
    const char *start = input;
    int converted = 0;
    for (; *format; format++) {
        if (isspace(*format)) {
            while (isspace(*input))
                input++;
            continue;
        }
        if (*format != '%' || *++format == '%') {
            if (*input != *format)
                break;
            input++;
            continue;
        }
        if (*format == 'n') {
            *va_arg(arguments, int *) = (int)(input - start);
            continue;
        }
        if (*format != 'd' && *format != 'u' && *format != 'x') {
            WARN_ONCE(1, "sscanf: unsupported conversion %%%c\n", *format);
            break;
        }
        bool negative = *format == 'd' && *input == '-';
        if (negative)
            input++;
        unsigned long value;
        if (!parse_digits(&input, *format == 'x' ? 16 : 10, &value))
            break;
        if (*format == 'd')
            *va_arg(arguments, int *) = negative ? -(int)value : (int)value;
        else
            *va_arg(arguments, unsigned int *) = (unsigned int)value;
        converted++;
    }
    return converted;
}

int sscanf(const char *input, const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    int converted = vsscanf(input, format, arguments);
    va_end(arguments);
    return converted;
}
