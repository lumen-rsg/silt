#include <limits.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef struct {
    char* output;
    size_t capacity;
    size_t length;
} FormatBuffer;

static void append_character(FormatBuffer* buffer, char character) {
    if (buffer->capacity > 0 && buffer->length + 1U < buffer->capacity) {
        buffer->output[buffer->length] = character;
    }
    buffer->length++;
}

static void append_repeat(FormatBuffer* buffer, char character, size_t count) {
    for (size_t index = 0; index < count; index++) {
        append_character(buffer, character);
    }
}

static void append_string(FormatBuffer* buffer, const char* string) {
    if (!string) string = "(null)";
    while (*string) append_character(buffer, *string++);
}

static size_t format_unsigned_digits(char digits[64], uint64_t value,
                                     unsigned base, int uppercase) {
    size_t length = 0;
    const char* alphabet = uppercase
        ? "0123456789ABCDEF" : "0123456789abcdef";
    do {
        digits[length++] = alphabet[value % base];
        value /= base;
    } while (value != 0);
    return length;
}

static void append_integer(FormatBuffer* buffer, uint64_t magnitude,
                           int negative, unsigned base, int uppercase,
                           int left, int plus, int space, int alt,
                           int zero_pad, int width, int precision) {
    char digits[64];
    size_t digit_count = 0;
    if (!(precision == 0 && magnitude == 0)) {
        digit_count = format_unsigned_digits(digits, magnitude, base, uppercase);
    }

    const char* prefix = "";
    size_t prefix_len = 0;
    if (base == 10) {
        if (negative) { prefix = "-"; prefix_len = 1; }
        else if (plus) { prefix = "+"; prefix_len = 1; }
        else if (space) { prefix = " "; prefix_len = 1; }
    } else if (alt) {
        if (base == 16 && magnitude != 0) {
            prefix = uppercase ? "0X" : "0x";
            prefix_len = 2;
        } else if (base == 8 && (digit_count == 0 || digits[digit_count - 1] != '0')) {
            prefix = "0";
            prefix_len = 1;
        }
    }

    size_t prec_zeros = (precision > 0 && (size_t)precision > digit_count)
        ? (size_t)precision - digit_count : 0;
    size_t total = prefix_len + prec_zeros + digit_count;
    size_t pad = (width > 0 && (size_t)width > total) ? (size_t)width - total : 0;
    int use_zero_pad = zero_pad && !left && precision < 0;

    if (!left && !use_zero_pad) append_repeat(buffer, ' ', pad);
    for (size_t index = 0; index < prefix_len; index++) append_character(buffer, prefix[index]);
    if (!left && use_zero_pad) append_repeat(buffer, '0', pad);
    append_repeat(buffer, '0', prec_zeros);
    while (digit_count > 0) append_character(buffer, digits[--digit_count]);
    if (left) append_repeat(buffer, ' ', pad);
}

enum LengthMod {
    LEN_DEFAULT = 0,
    LEN_HH,
    LEN_H,
    LEN_L,
    LEN_LL,
    LEN_J,
    LEN_Z,
    LEN_T,
    LEN_CAP_L,
};

static int64_t pop_signed(va_list* arguments, enum LengthMod length) {
    switch (length) {
        case LEN_HH: return (signed char)va_arg(*arguments, int);
        case LEN_H:  return (short)va_arg(*arguments, int);
        case LEN_L:  return va_arg(*arguments, long);
        case LEN_LL: return va_arg(*arguments, long long);
        case LEN_J:  return va_arg(*arguments, intmax_t);
        case LEN_Z:  return (int64_t)va_arg(*arguments, size_t);
        case LEN_T:  return va_arg(*arguments, ptrdiff_t);
        default:     return va_arg(*arguments, int);
    }
}

static uint64_t pop_unsigned(va_list* arguments, enum LengthMod length) {
    switch (length) {
        case LEN_HH: return (unsigned char)va_arg(*arguments, unsigned int);
        case LEN_H:  return (unsigned short)va_arg(*arguments, unsigned int);
        case LEN_L:  return va_arg(*arguments, unsigned long);
        case LEN_LL: return va_arg(*arguments, unsigned long long);
        case LEN_J:  return va_arg(*arguments, uintmax_t);
        case LEN_Z:  return va_arg(*arguments, size_t);
        case LEN_T:  return (uint64_t)va_arg(*arguments, ptrdiff_t);
        default:     return va_arg(*arguments, unsigned int);
    }
}

#include "format-float.h"

int vsnprintf(char* output, size_t capacity, const char* format, va_list arguments) {
    FormatBuffer buffer = { .output = output, .capacity = capacity };
    va_list args;
    va_copy(args, arguments);
    while (*format) {
        if (*format++ != '%') {
            append_character(&buffer, format[-1]);
            continue;
        }
        if (*format == '%') {
            append_character(&buffer, *format++);
            continue;
        }
        int left = 0, plus = 0, space = 0, alt = 0, zero_pad = 0;
        while (*format == '-' || *format == '+' || *format == ' '
               || *format == '#' || *format == '0') {
            if (*format == '-') left = 1;
            else if (*format == '+') plus = 1;
            else if (*format == ' ') space = 1;
            else if (*format == '#') alt = 1;
            else if (*format == '0') zero_pad = 1;
            format++;
        }
        int width = 0;
        if (*format == '*') {
            width = va_arg(args, int);
            format++;
            if (width < 0) {
                left = 1;
                width = width == INT32_MIN ? INT32_MAX : -width;
            }
        } else {
            while (*format >= '0' && *format <= '9') {
                if (width < 100000) width = width * 10 + (*format - '0');
                format++;
            }
        }
        int precision = -1;
        if (*format == '.') {
            format++;
            if (*format == '*') {
                precision = va_arg(args, int);
                format++;
                if (precision < 0) precision = -1;
            } else {
                precision = 0;
                while (*format >= '0' && *format <= '9') {
                    if (precision < 100000) precision = precision * 10 + (*format - '0');
                    format++;
                }
            }
        }
        enum LengthMod length_mod = LEN_DEFAULT;
        if (*format == 'h') {
            format++;
            if (*format == 'h') { length_mod = LEN_HH; format++; }
            else length_mod = LEN_H;
        } else if (*format == 'l') {
            format++;
            if (*format == 'l') { length_mod = LEN_LL; format++; }
            else length_mod = LEN_L;
        } else if (*format == 'j') { length_mod = LEN_J; format++; }
        else if (*format == 'z') { length_mod = LEN_Z; format++; }
        else if (*format == 't') { length_mod = LEN_T; format++; }
        else if (*format == 'L') { length_mod = LEN_CAP_L; format++; }

        char conversion = *format ? *format++ : '\0';
        if (conversion == 's') {
            const char* value = va_arg(args, const char*);
            if (!value) value = "(null)";
            size_t length = 0;
            while ((precision < 0 || length < (size_t)precision) && value[length]) length++;
            size_t padding = width > 0 && (size_t)width > length ? (size_t)width - length : 0;
            if (!left) append_repeat(&buffer, ' ', padding);
            for (size_t index = 0; index < length; index++) append_character(&buffer, value[index]);
            if (left) append_repeat(&buffer, ' ', padding);
        } else if (conversion == 'c') {
            char ch = (char)va_arg(args, int);
            size_t padding = width > 1 ? (size_t)width - 1U : 0;
            if (!left) append_repeat(&buffer, ' ', padding);
            append_character(&buffer, ch);
            if (left) append_repeat(&buffer, ' ', padding);
        } else if (conversion == 'd' || conversion == 'i') {
            int64_t value = pop_signed(&args, length_mod);
            uint64_t magnitude = value < 0 ? 0ULL - (uint64_t)value : (uint64_t)value;
            append_integer(&buffer, magnitude, value < 0, 10, 0,
                           left, plus, space, alt, zero_pad, width, precision);
        } else if (conversion == 'u' || conversion == 'x'
                   || conversion == 'X' || conversion == 'o') {
            uint64_t value = pop_unsigned(&args, length_mod);
            unsigned base = conversion == 'o' ? 8U
                : conversion == 'u' ? 10U : 16U;
            append_integer(&buffer, value, 0, base, conversion == 'X',
                           left, 0, 0, alt, zero_pad, width, precision);
        } else if (conversion == 'f' || conversion == 'F'
                   || conversion == 'e' || conversion == 'E'
                   || conversion == 'g' || conversion == 'G'
                   || conversion == 'a' || conversion == 'A') {
            double value = pop_double(&args, length_mod);
            append_float(&buffer, value, conversion,
                         left, plus, space, alt, zero_pad, width, precision);
        } else if (conversion == 'p') {
            uintptr_t ptr = (uintptr_t)va_arg(args, void*);
            char digits[64];
            size_t digit_count = format_unsigned_digits(digits, ptr, 16, 0);
            size_t total = 2U + digit_count;
            size_t padding = width > 0 && (size_t)width > total ? (size_t)width - total : 0;
            if (!left) append_repeat(&buffer, ' ', padding);
            append_string(&buffer, "0x");
            while (digit_count > 0) append_character(&buffer, digits[--digit_count]);
            if (left) append_repeat(&buffer, ' ', padding);
        } else if (conversion != '\0') {
            append_character(&buffer, '%');
            append_character(&buffer, conversion);
        }
    }
    va_end(args);
    if (capacity > 0) {
        size_t terminal = buffer.length < capacity ? buffer.length : capacity - 1U;
        output[terminal] = '\0';
    }
    return (int)buffer.length;
}

int snprintf(char* output, size_t capacity, const char* format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = vsnprintf(output, capacity, format, arguments);
    va_end(arguments);
    return result;
}

int sprintf(char* output, const char* format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = vsnprintf(output, SIZE_MAX, format, arguments);
    va_end(arguments);
    return result;
}
