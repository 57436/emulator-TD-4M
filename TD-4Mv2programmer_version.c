#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <ctype.h>

#define ROM_SIZE 256

/* ==========================================================================
 *  TD4-M — учебный процессор
 *  Согласно ТЗ: "Описание процессора TD4-M (расширенное, ревизия — исходная)"
 * ========================================================================== */
typedef struct {
    uint8_t a, b, d;        /* РОН: A, B, D (4 бита) */
    uint8_t h, l;           /* HL — указатель (8 бит: H:L) */
    uint8_t pch, pcl;       /* PC — счётчик команд (8 бит: PCH:PCL) */
    uint8_t in, out;        /* порты ввода-вывода (4 бита) */
    uint8_t carry;          /* флаг C */
    uint8_t zero;           /* флаг Z */
    uint8_t rom[ROM_SIZE];
    uint32_t warned_opcode_mask;
    /* Очередь значений IN */
    uint8_t in_queue[256];
    int     in_queue_size;
    int     in_queue_pos;
} td4_t;

/* ==========================================================================
 *  Имена опкодов верхнего уровня
 * ========================================================================== */
static const char *opcode_name(uint8_t alu) {
    static const char *name[] = {
        "ADD A,im ", "MOV A,B  ", "IN A     ", "MOV A,im ",
        "MOV B,A  ", "ADD B,im ", "IN B     ", "MOV B,im ",
        "MOV D,im ", "OUT B    ", "MOV L,im ", "OUT im   ",
        "MOV H,im ", "EXT 0xD  ", "JNC im   ", "JMP im   ",
    };
    return name[alu & 0xF];
}

/* ==========================================================================
 *  Имена подкоманд для опкода 0xD
 * ========================================================================== */
static const char *subD_name(uint8_t sub) {
    static const char *name[] = {
        "ADD A,B  ", "OUT A    ", "NOT A    ", "MOV A,D  ",
        "MOV D,A  ", "MOV D,B  ", "MOV B,D  ", "OUT D    ",
        "JMP HL   ", "MOV L,A  ", "MOV A,L  ", "MOV H,A  ",
        "MOV A,H  ", "SHL A    ", "SHR A    ", "JZ HL    ",
    };
    return name[sub & 0xF];
}

/* ==========================================================================
 *  PC/HL helpers
 * ========================================================================== */
static uint16_t td4_get_pc(const td4_t *t) {
    return ((uint16_t)t->pch << 4) | (t->pcl & 0xF);
}
static void td4_set_pc(td4_t *t, uint16_t pc) {
    t->pcl = pc & 0xF;
    t->pch = (pc >> 4) & 0xF;
}
static uint16_t td4_get_hl(const td4_t *t) {
    return ((uint16_t)t->h << 4) | (t->l & 0xF);
}

static void td4_reset_state(td4_t *t) {
    t->a = 0; t->b = 0; t->d = 0;
    t->h = 0; t->l = 0;
    t->pch = 0; t->pcl = 0;
    t->in = 0; t->out = 0;
    t->carry = 0; t->zero = 0;
    t->warned_opcode_mask = 0;
    /* очередь IN не сбрасываем — управляется :in */
}

/* ==========================================================================
 *  НОВОЕ: разбор строки как 4-битного значения
 *  Принимает: "1010" (binary) или "A"/"0xA" (hex)
 *  Возвращает 0 при успехе, -1 при ошибке.
 * ========================================================================== */
static int td4_parse_value(const char *s, uint8_t *out) {
    assert(s);
    assert(out);
    /* Пропускаем пробелы */
    while (*s && isspace((unsigned char)*s)) s++;
    if (*s == '\0') return -1;
    /* Проверяем, что вся строка состоит только из 0 и 1 (длиной 4) */
    size_t len = strlen(s);
    /* Убираем завершающие пробелы */
    while (len > 0 && isspace((unsigned char)s[len-1])) len--;
    if (len == 4) {
        int is_bin = 1;
        for (size_t i = 0; i < 4; i++) {
            if (s[i] != '0' && s[i] != '1') { is_bin = 0; break; }
        }
        if (is_bin) {
            uint8_t v = 0;
            for (int i = 0; i < 4; i++) v = (uint8_t)((v << 1) | (s[i] - '0'));
            *out = v;
            return 0;
        }
    }
    /* Иначе — hex */
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    char *end = NULL;
    long v = strtol(s, &end, 16);
    if (end == s) return -1;
    if (v < 0 || v > 15) return -1;
    /* Убедимся, что после числа только пробелы */
    while (*end && isspace((unsigned char)*end)) end++;
    if (*end != '\0') return -1;
    *out = (uint8_t)(v & 0xF);
    return 0;
}

/* ==========================================================================
 *  НОВОЕ: чтение значения IN — из очереди или из stdin
 *  Принимает бинарные (4 бита) или hex-значения.
 * ========================================================================== */
static int td4_read_in(td4_t *t, FILE *in, FILE *out, uint8_t *value) {
    assert(t);
    assert(value);
    if (t->in_queue_pos < t->in_queue_size) {
        *value = t->in_queue[t->in_queue_pos++];
        if (out) {
            /* Вывод в бинарном виде */
            if (fprintf(out, "IN[%d/%d]: %c%c%c%c\n",
                        t->in_queue_pos, t->in_queue_size,
                        (*value >> 3) & 1 ? '1' : '0',
                        (*value >> 2) & 1 ? '1' : '0',
                        (*value >> 1) & 1 ? '1' : '0',
                        (*value >> 0) & 1 ? '1' : '0') < 0)
                return -1;
        }
        return 0;
    }
    /* Fallback: чтение из stdin (строка) */
    if (in) {
        char buf[64];
        if (out) {
            if (fprintf(out, "IN (bin/hex): ") < 0) return -1;
            fflush(out);
        }
        if (!fgets(buf, sizeof(buf), in)) return -1;
        uint8_t v = 0;
        if (td4_parse_value(buf, &v) < 0) {
            fprintf(stderr, "Ошибка: неверный формат '%s'. "
                            "Ожидается 4 бита (0000..1111) или hex (0..F).\n", buf);
            return -1;
        }
        *value = v;
        if (out) {
            if (fprintf(out, "IN = %c%c%c%c\n",
                        (v >> 3) & 1 ? '1' : '0',
                        (v >> 2) & 1 ? '1' : '0',
                        (v >> 1) & 1 ? '1' : '0',
                        (v >> 0) & 1 ? '1' : '0') < 0)
                return -1;
        }
        return 0;
    }
    *value = 0;
    return 0;
}

/* ==========================================================================
 *  Классификация опкода
 * ========================================================================== */
static int td4_classify_opcode(uint8_t alu, uint8_t imm) {
    (void)imm;
    switch (alu) {
    case 0x0: case 0x1: case 0x2: case 0x3:
    case 0x4: case 0x5: case 0x6: case 0x7:
    case 0x8: case 0x9: case 0xA: case 0xB:
    case 0xC: case 0xD:
        return 0;
    case 0xE: case 0xF:
        return 1;
    default:
        return 2;
    }
}

/* ==========================================================================
 *  Ядро процессора
 * ========================================================================== */
static int td4_step(td4_t *t, FILE *in, FILE *out) {
    assert(t);
    const uint16_t pc = td4_get_pc(t);
    const uint8_t ins = t->rom[pc];
    const uint8_t alu = (ins >> 4) & 0xF;
    const uint8_t imm = (ins >> 0) & 0xF;

    int cls = td4_classify_opcode(alu, imm);
    if (cls == 1) {
        if (!(t->warned_opcode_mask & (1u << alu))) {
            fprintf(stderr,
                "\n[!] ПРЕДУПРЕЖДЕНИЕ: частично совместимая команда 0x%X (%s) "
                "с imm=0x%X на PC=0x%02X.\n"
                "    Поведение отличается от TD4.\n\n",
                alu, opcode_name(alu), imm, pc);
            t->warned_opcode_mask |= (1u << alu);
        }
    }

    /* --- IN A (0x2_) / IN B (0x6_) --- */
    if (alu == 2 || alu == 6) {
        uint8_t v = 0;
        if (td4_read_in(t, in, out, &v) < 0) return -1;
        t->in = v & 0xF;
    }

    uint16_t next_pc = pc + 1;

    switch (alu) {
    case 0x0: {
        uint8_t result = t->a + imm;
        t->carry = (result > 15) ? 1 : 0;
        t->a = result & 0xF;
        t->zero = (t->a == 0) ? 1 : 0;
        break;
    }
    case 0x1: {
        if (imm == 0) {
            t->a = t->b; t->carry = 0; t->zero = 0;
        } else {
            uint8_t result = t->b + imm;
            t->carry = (result > 15) ? 1 : 0;
            t->a = result & 0xF;
            t->zero = (t->a == 0) ? 1 : 0;
        }
        break;
    }
    case 0x2: {
        if (imm == 0) {
            t->a = t->in; t->carry = 0; t->zero = 0;
        } else {
            uint8_t result = t->in + imm;
            t->carry = (result > 15) ? 1 : 0;
            t->a = result & 0xF;
            t->zero = (t->a == 0) ? 1 : 0;
        }
        break;
    }
    case 0x3:
        t->a = imm; t->carry = 0; t->zero = 0;
        break;
    case 0x4: {
        if (imm == 0) {
            t->b = t->a; t->carry = 0; t->zero = 0;
        } else {
            uint8_t result = t->a + imm;
            t->carry = (result > 15) ? 1 : 0;
            t->b = result & 0xF;
            t->zero = (t->b == 0) ? 1 : 0;
        }
        break;
    }
    case 0x5: {
        uint8_t result = t->b + imm;
        t->carry = (result > 15) ? 1 : 0;
        t->b = result & 0xF;
        t->zero = (t->b == 0) ? 1 : 0;
        break;
    }
    case 0x6: {
        if (imm == 0) {
            t->b = t->in; t->carry = 0; t->zero = 0;
        } else {
            uint8_t result = t->in + imm;
            t->carry = (result > 15) ? 1 : 0;
            t->b = result & 0xF;
            t->zero = (t->b == 0) ? 1 : 0;
        }
        break;
    }
    case 0x7:
        t->b = imm; t->carry = 0; t->zero = 0;
        break;
    case 0x8:
        t->d = imm; t->carry = 0; t->zero = 0;
        break;
    case 0x9: {
        if (imm == 0) {
            t->out = t->b; t->carry = 0; t->zero = 0;
        } else {
            uint8_t result = t->b + imm;
            t->carry = (result > 15) ? 1 : 0;
            t->out = result & 0xF;
            t->zero = (t->out == 0) ? 1 : 0;
        }
        break;
    }
    case 0xA:
        t->l = imm; t->carry = 0; t->zero = 0;
        break;
    case 0xB:
        t->out = imm; t->carry = 0; t->zero = 0;
        break;
    case 0xC:
        t->h = imm; t->carry = 0; t->zero = 0;
        break;
    case 0xD: {
        switch (imm) {
        case 0x0: {
            uint8_t result = t->a + t->b;
            t->carry = (result > 15) ? 1 : 0;
            t->a = result & 0xF;
            t->zero = (t->a == 0) ? 1 : 0;
            break;
        }
        case 0x1: t->out = t->a; t->carry = 0; t->zero = 0; break;
        case 0x2: {
            t->a = (~t->a) & 0xF;
            t->carry = 0;
            t->zero = (t->a == 0) ? 1 : 0;
            break;
        }
        case 0x3: t->a = t->d; t->carry = 0; t->zero = 0; break;
        case 0x4: t->d = t->a; t->carry = 0; t->zero = 0; break;
        case 0x5: t->d = t->b; t->carry = 0; t->zero = 0; break;
        case 0x6: t->b = t->d; t->carry = 0; t->zero = 0; break;
        case 0x7: t->out = t->d; t->carry = 0; t->zero = 0; break;
        case 0x8: next_pc = td4_get_hl(t); break;
        case 0x9: t->l = t->a; t->carry = 0; t->zero = 0; break;
        case 0xA: t->a = t->l; t->carry = 0; t->zero = 0; break;
        case 0xB: t->h = t->a; t->carry = 0; t->zero = 0; break;
        case 0xC: t->a = t->h; t->carry = 0; t->zero = 0; break;
        case 0xD: {
            t->a = (t->a << 1) & 0xF;
            t->carry = 0;
            t->zero = (t->a == 0) ? 1 : 0;
            break;
        }
        case 0xE: {
            t->a = (t->a >> 1) & 0xF;
            t->carry = 0;
            t->zero = (t->a == 0) ? 1 : 0;
            break;
        }
        case 0xF: if (t->zero) next_pc = td4_get_hl(t); break;
        }
        break;
    }
    case 0xE:
        if (!t->carry) {
            t->pcl = imm;
            next_pc = td4_get_pc(t);
            goto done;
        }
        break;
    case 0xF:
        t->pcl = imm;
        next_pc = td4_get_pc(t);
        goto done;
    }

    td4_set_pc(t, next_pc & 0xFF);

done:
    if (out) {
        if (alu == 0xD) {
            if (fprintf(out,
                "PC:%02X  EXT %s  A:%X B:%X D:%X H:%X L:%X OUT:%X C:%X Z:%X\n",
                pc, subD_name(imm), t->a, t->b, t->d, t->h, t->l, t->out,
                t->carry, t->zero) < 0) return -1;
        } else {
            if (fprintf(out,
                "PC:%02X  %s  IM:%X  A:%X B:%X D:%X H:%X L:%X OUT:%X C:%X Z:%X\n",
                pc, opcode_name(alu), imm, t->a, t->b, t->d, t->h, t->l, t->out,
                t->carry, t->zero) < 0) return -1;
        }
    }
    return 0;
}

/* ==========================================================================
 *  Ассемблер
 * ========================================================================== */
static void lowerify(char *s, size_t len) {
    for (size_t i = 0; i < len; i++) {
        const int ch = s[i];
        if (ch >= 'A' && ch <= 'Z') s[i] = ch ^ 32;
    }
}

static int td4_asm(td4_t *t, FILE *in, FILE *err) {
    assert(t); assert(in); assert(err);
    int s = 0, line = 1;
    memset(t, 0, sizeof (*t));
    t->in_queue_size = 0;
    t->in_queue_pos = 0;
    for (s = 0; s < ROM_SIZE + 1; line++) {
        char buf[256] = { 0, }, op[16] = { 0,}, a1[16] = { 0, }, a2[16] = { 0, };
        int args = 0;
        lowerify(op, sizeof (op));
        lowerify(a1, sizeof(a1));
        lowerify(a2, sizeof(a2));
        if (!fgets(buf, sizeof(buf), in)) break;
        for (size_t i = 0; i < sizeof(buf); i++) {
            const int ch = buf[i];
            if (ch == ';' || ch == '#') buf[i] = '\0';
        }
        args = sscanf(buf, "%15s %15s %15s", op, a1, a2);
        if (args <= 0) continue;
        size_t l1 = strlen(a1);
        if (l1 > 0 && a1[l1-1] == ',') a1[l1-1] = '\0';

        if (!strcmp(op, "add")) {
            if (args < 3) return -1;
            if (!strcmp(a1, "a")) {
                if (!strcmp(a2, "b")) t->rom[s++ % ROM_SIZE] = 0xD0;
                else t->rom[s++ % ROM_SIZE] = (0x0 << 4) | (atoi(a2) & 0xF);
            } else if (!strcmp(a1, "b")) {
                t->rom[s++ % ROM_SIZE] = (0x5 << 4) | (atoi(a2) & 0xF);
            } else return -1;
        } else if (!strcmp(op, "mov")) {
            if (args < 3) return -1;
            if (!strcmp(a1, "a")) {
                if (!strcmp(a2, "b"))    t->rom[s++ % ROM_SIZE] = 0x10;
                else if (!strcmp(a2, "d")) t->rom[s++ % ROM_SIZE] = 0xD3;
                else if (!strcmp(a2, "h")) t->rom[s++ % ROM_SIZE] = 0xDC;
                else if (!strcmp(a2, "l")) t->rom[s++ % ROM_SIZE] = 0xDA;
                else t->rom[s++ % ROM_SIZE] = (0x3 << 4) | (atoi(a2) & 0xF);
            } else if (!strcmp(a1, "b")) {
                if (!strcmp(a2, "a")) t->rom[s++ % ROM_SIZE] = 0x40;
                else if (!strcmp(a2, "d")) t->rom[s++ % ROM_SIZE] = 0xD6;
                else t->rom[s++ % ROM_SIZE] = (0x7 << 4) | (atoi(a2) & 0xF);
            } else if (!strcmp(a1, "d")) {
                if (!strcmp(a2, "a")) t->rom[s++ % ROM_SIZE] = 0xD4;
                else if (!strcmp(a2, "b")) t->rom[s++ % ROM_SIZE] = 0xD5;
                else t->rom[s++ % ROM_SIZE] = (0x8 << 4) | (atoi(a2) & 0xF);
            } else if (!strcmp(a1, "l")) {
                if (!strcmp(a2, "a")) t->rom[s++ % ROM_SIZE] = 0xD9;
                else t->rom[s++ % ROM_SIZE] = (0xA << 4) | (atoi(a2) & 0xF);
            } else if (!strcmp(a1, "h")) {
                if (!strcmp(a2, "a")) t->rom[s++ % ROM_SIZE] = 0xDB;
                else t->rom[s++ % ROM_SIZE] = (0xC << 4) | (atoi(a2) & 0xF);
            } else return -1;
        } else if (!strcmp(op, "in")) {
            if (args < 2) return -1;
            if (!strcmp(a1, "a")) {
                if (args == 3) t->rom[s++ % ROM_SIZE] = (0x2 << 4) | (atoi(a2) & 0xF);
                else t->rom[s++ % ROM_SIZE] = 0x20;
            } else if (!strcmp(a1, "b")) {
                if (args == 3) t->rom[s++ % ROM_SIZE] = (0x6 << 4) | (atoi(a2) & 0xF);
                else t->rom[s++ % ROM_SIZE] = 0x60;
            } else return -1;
        } else if (!strcmp(op, "out")) {
            if (args < 2) return -1;
            if (!strcmp(a1, "a")) t->rom[s++ % ROM_SIZE] = 0xD1;
            else if (!strcmp(a1, "d")) t->rom[s++ % ROM_SIZE] = 0xD7;
            else if (!strcmp(a1, "b")) {
                if (args == 3) t->rom[s++ % ROM_SIZE] = (0x9 << 4) | (atoi(a2) & 0xF);
                else t->rom[s++ % ROM_SIZE] = 0x90;
            } else t->rom[s++ % ROM_SIZE] = (0xB << 4) | (atoi(a1) & 0xF);
        } else if (!strcmp(op, "jnc")) {
            if (args < 2) return -1;
            t->rom[s++ % ROM_SIZE] = (0xE << 4) | (atoi(a1) & 0xF);
        } else if (!strcmp(op, "jmp")) {
            if (args < 2) return -1;
            if (!strcmp(a1, "hl")) t->rom[s++ % ROM_SIZE] = 0xD8;
            else t->rom[s++ % ROM_SIZE] = (0xF << 4) | (atoi(a1) & 0xF);
        } else if (!strcmp(op, "jz")) {
            if (args != 2 || strcmp(a1, "hl")) return -1;
            t->rom[s++ % ROM_SIZE] = 0xDF;
        } else if (!strcmp(op, "not")) {
            if (args != 2 || strcmp(a1, "a")) return -1;
            t->rom[s++ % ROM_SIZE] = 0xD2;
        } else if (!strcmp(op, "shl")) {
            if (args != 2 || strcmp(a1, "a")) return -1;
            t->rom[s++ % ROM_SIZE] = 0xDD;
        } else if (!strcmp(op, "shr")) {
            if (args != 2 || strcmp(a1, "a")) return -1;
            t->rom[s++ % ROM_SIZE] = 0xDE;
        } else {
            fprintf(err, "invalid operation on line %d: '%s'\n", line, buf);
            return -1;
        }
        if (s > ROM_SIZE) {
            fprintf(err, "too many instructions (>%d) on line %d\n", ROM_SIZE, line);
            return -1;
        }
    }
    return 0;
}

/* ==========================================================================
 *  fopen_or_die
 * ========================================================================== */
static FILE *fopen_or_die(const char *file, const char *mode) {
    const int e = errno;
    errno = 0;
    FILE *f = fopen(file, mode);
    if (!f) {
        fprintf(stderr, "Cannot open '%s': %s\n", file, strerror(errno));
        exit(1);
    }
    errno = e;
    return f;
}

/* ==========================================================================
 *  Загрузчики
 * ========================================================================== */
static int td4_load_hex_file(td4_t *t, const char *filename) {
    FILE *f = fopen(filename, "r");
    if (!f) { fprintf(stderr, "Cannot open '%s': %s\n", filename, strerror(errno)); return -1; }
    memset(t->rom, 0, sizeof(t->rom));
    td4_reset_state(t);
    t->in_queue_size = 0;
    t->in_queue_pos = 0;
    int index = 0, ch, tlen = 0, comment = 0;
    char tok[8];
    while ((ch = fgetc(f)) != EOF) {
        if (ch == '#') { comment = 1; continue; }
        if (comment) { if (ch == '\n') comment = 0; continue; }
        if (isspace(ch) || ch == ',' || ch == ';') {
            if (tlen > 0) {
                tok[tlen] = '\0';
                if (tlen > 2 || index >= ROM_SIZE) { fclose(f); return -1; }
                char *end; long v = strtol(tok, &end, 16);
                if (!end || *end) { fclose(f); return -1; }
                t->rom[index++] = (uint8_t)(v & 0xFF);
                tlen = 0;
            }
            continue;
        }
        if (tlen == 1 && tok[0] == '0' && (ch == 'x' || ch == 'X')) { tlen = 0; continue; }
        if (isxdigit(ch)) { if (tlen < 7) tok[tlen++] = (char)ch; }
        else { fclose(f); return -1; }
    }
    if (tlen > 0 && index < ROM_SIZE) {
        tok[tlen] = '\0';
        char *end; long v = strtol(tok, &end, 16);
        if (end && !*end) t->rom[index++] = (uint8_t)(v & 0xFF);
    }
    fclose(f);
    printf("Загружено %d байт.\n", index);
    return 0;
}

static int td4_load_bin_file(td4_t *t, const char *filename) {
    FILE *f = fopen(filename, "rb");
    if (!f) { fprintf(stderr, "Cannot open '%s': %s\n", filename, strerror(errno)); return -1; }
    memset(t->rom, 0, sizeof(t->rom));
    td4_reset_state(t);
    t->in_queue_size = 0;
    t->in_queue_pos = 0;
    size_t got = fread(t->rom, 1, ROM_SIZE, f);
    if (ferror(f)) { fclose(f); return -1; }
    if (got < ROM_SIZE) fprintf(stderr, "Warning: %zu bytes (ROM=%d), rest padded.\n", got, ROM_SIZE);
    fclose(f);
    printf("Загружено %zu байт.\n", got);
    return 0;
}

static int td4_load_txt_file(td4_t *t, const char *filename) {
    FILE *f = fopen(filename, "r");
    if (!f) { fprintf(stderr, "Cannot open '%s': %s\n", filename, strerror(errno)); return -1; }
    memset(t->rom, 0, sizeof(t->rom));
    td4_reset_state(t);
    t->in_queue_size = 0;
    t->in_queue_pos = 0;
    char line[512];
    int index = 0, line_no = 0;
    while (fgets(line, sizeof(line), f)) {
        line_no++;
        char *p = line;
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p == '\0' || *p == '#' || *p == ';') continue;
        if (p[0] == '/' && p[1] == '/') continue;
        char clean[16]; int n = 0;
        int is_bin = 1;
        for (char *q = p; *q && *q != '\n'; q++) {
            if (*q == ' ' || *q == '\t') continue;
            if (*q == '0' || *q == '1') { if (n >= 8) { is_bin = 0; break; } clean[n++] = *q; }
            else { is_bin = 0; break; }
        }
        if (is_bin && n == 8) {
            uint8_t v = 0;
            for (int i = 0; i < 8; i++) v = (uint8_t)((v << 1) | (clean[i] - '0'));
            if (index >= ROM_SIZE) break;
            t->rom[index++] = v;
            continue;
        }
        while (*p && isspace((unsigned char)*p)) p++;
        if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
        char tok[8]; int tl = 0;
        while (*p && isxdigit((unsigned char)*p) && tl < 2) tok[tl++] = *p++;
        if (tl > 0) {
            tok[tl] = '\0';
            char *end; long v = strtol(tok, &end, 16);
            if (end && !*end) {
                if (index >= ROM_SIZE) break;
                t->rom[index++] = (uint8_t)(v & 0xFF);
                continue;
            }
        }
        fprintf(stderr, "Warning, строка %d не распознана: '%s'\n", line_no, line);
    }
    fclose(f);
    printf("Загружено %d байт.\n", index);
    return 0;
}

static int td4_detect_format(const char *filename) {
    FILE *f = fopen(filename, "rb");
    if (!f) return -1;
    unsigned char buf[1024];
    size_t n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    if (n == 0) return 0;
    int has_letters = 0, only_hex = 1, only_bin = 1;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = buf[i];
        if (c >= 0x80 || c == 0) return 0;
        if (isalpha(c) && c != 'x' && c != 'X') has_letters = 1;
        if (!(isxdigit(c) || isspace(c) || c == ',' || c == ';' ||
              c == '/' || c == '#' || c == 'x' || c == 'X')) only_hex = 0;
        if (c != '0' && c != '1' && !isspace(c)) only_bin = 0;
    }
    if (has_letters) return 2;
    if (only_bin) return 2;
    if (only_hex) return 1;
    return 0;
}

static int td4_load_file_auto(td4_t *t, const char *filename) {
    int fmt = td4_detect_format(filename);
    if (fmt == 1) { printf("Формат: hex\n"); return td4_load_hex_file(t, filename); }
    if (fmt == 2) { printf("Формат: txt\n"); return td4_load_txt_file(t, filename); }
    if (fmt == 0) { printf("Формат: bin\n"); return td4_load_bin_file(t, filename); }
    return -1;
}

/* ==========================================================================
 *  Вывод состояния и ROM
 * ========================================================================== */
static void td4_print_state(const td4_t *t) {
    uint16_t pc = td4_get_pc(t);
    uint16_t hl = td4_get_hl(t);
    printf("+-------------------------------------------------------------------+\n");
    printf("|                            TD4-M STATE                            |\n");
    printf("+-------------------------------------------------------------------+\n");
    printf("| PC=%3u (0x%02X)  HL=%3u (0x%02X)  PCH=%X PCL=%X  H=%X L=%X                |\n",
        pc, pc, hl, hl, t->pch, t->pcl, t->h, t->l);
    printf("| A=%X (%c%c%c%c)  B=%X (%c%c%c%c)  D=%X (%c%c%c%c)                                |\n",
        t->a, (t->a>>3)&1?'1':'0', (t->a>>2)&1?'1':'0', (t->a>>1)&1?'1':'0', t->a&1?'1':'0',
        t->b, (t->b>>3)&1?'1':'0', (t->b>>2)&1?'1':'0', (t->b>>1)&1?'1':'0', t->b&1?'1':'0',
        t->d, (t->d>>3)&1?'1':'0', (t->d>>2)&1?'1':'0', (t->d>>1)&1?'1':'0', t->d&1?'1':'0');
    printf("| OUT=%X (%c%c%c%c)   IN=%X (%c%c%c%c)   C=%d  Z=%d                             |\n",
        t->out, (t->out>>3)&1?'1':'0', (t->out>>2)&1?'1':'0',
                (t->out>>1)&1?'1':'0', t->out&1?'1':'0',
        t->in,  (t->in>>3)&1?'1':'0',  (t->in>>2)&1?'1':'0',
                (t->in>>1)&1?'1':'0',  t->in&1?'1':'0',
        t->carry, t->zero);
    if (pc < ROM_SIZE) {
        uint8_t ins = t->rom[pc];
        uint8_t alu = (ins >> 4) & 0xF;
        uint8_t imm = ins & 0xF;
        const char *name = (alu == 0xD) ? subD_name(imm) : opcode_name(alu);
        printf("| NEXT: %s  (bin: %c%c%c%c %c%c%c%c)                                 |\n",
            name,
            (ins>>7)&1?'1':'0', (ins>>6)&1?'1':'0', (ins>>5)&1?'1':'0', (ins>>4)&1?'1':'0',
            (ins>>3)&1?'1':'0', (ins>>2)&1?'1':'0', (ins>>1)&1?'1':'0', ins&1?'1':'0');
    }
    printf("+-------------------------------------------------------------------+\n");
}

static void td4_print_rom(const td4_t *t) {
    uint16_t cur_pc = td4_get_pc(t);
    int last = 15;
    for (int i = ROM_SIZE - 1; i >= 0; i--) if (t->rom[i] != 0) { last = i; break; }
    if (last < 31) last = 31;
    printf("ROM (0x00..0x%02X, всего %d байт):\n", last, ROM_SIZE);
    for (int i = 0; i <= last; i++) {
        const uint8_t ins = t->rom[i];
        const uint8_t alu = (ins >> 4) & 0xF;
        const uint8_t imm = ins & 0xF;
        const char *name = (alu == 0xD) ? subD_name(imm) : opcode_name(alu);
        printf("  %s[%02X] 0x%02X  %c%c%c%c %c%c%c%c  %s\n",
            ((uint16_t)i == cur_pc) ? "->" : "  ", i, ins,
            (ins>>7)&1?'1':'0', (ins>>6)&1?'1':'0', (ins>>5)&1?'1':'0', (ins>>4)&1?'1':'0',
            (ins>>3)&1?'1':'0', (ins>>2)&1?'1':'0', (ins>>1)&1?'1':'0', ins&1?'1':'0',
            name);
    }
}

/* ==========================================================================
 *  Запуск
 * ========================================================================== */
static int td4_run_program(td4_t *t, int steps, int step_mode) {
    if (steps <= 0) steps = 16;
    if (steps > 1000000) steps = 1000000;
    for (int i = 0; i < steps; i++) {
        if (td4_step(t, NULL, NULL) < 0) break;
        td4_print_state(t);
        if (step_mode && i + 1 < steps) {
            printf("--- шаг %d из %d, Enter — далее, 'q' — стоп ---\n", i + 1, steps);
            fflush(stdout);
            char line[32];
            if (!fgets(line, sizeof(line), stdin)) return -1;
            if (line[0] == 'q' || line[0] == 'Q') return -1;
        }
    }
    return 0;
}

/* ==========================================================================
 *  НОВОЕ: парсер команды :in — принимает бинарные ИЛИ hex-значения
 * ========================================================================== */
static int td4_parse_in_command(td4_t *t, const char *args) {
    assert(t);
    assert(args);
    t->in_queue_size = 0;
    t->in_queue_pos = 0;
    const char *p = args;
    int count = 0;
    while (*p) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p == '\0') break;
        /* Определяем конец токена */
        const char *tok_start = p;
        while (*p && !isspace((unsigned char)*p)) p++;
        char tok[16];
        size_t len = (size_t)(p - tok_start);
        if (len >= sizeof(tok)) {
            fprintf(stderr, "Ошибка: слишком длинный токен\n");
            return -1;
        }
        memcpy(tok, tok_start, len);
        tok[len] = '\0';

        uint8_t v = 0;
        if (td4_parse_value(tok, &v) < 0) {
            fprintf(stderr,
                "Ошибка: неверный формат '%s'. "
                "Ожидается 4 бита (0000..1111) или hex (0..F).\n", tok);
            return -1;
        }
        if (t->in_queue_size >= (int)sizeof(t->in_queue)) {
            fprintf(stderr, "Ошибка: очередь переполнена\n");
            return -1;
        }
        t->in_queue[t->in_queue_size++] = v;
        count++;
    }
    if (count == 0) {
        fprintf(stderr, "Ошибка: не указано ни одного значения\n");
        return -1;
    }
    /* Вывод очереди в бинарном виде */
    printf("Очередь IN: %d значений [", count);
    for (int i = 0; i < t->in_queue_size; i++) {
        uint8_t v = t->in_queue[i];
        printf("%c%c%c%c%s",
               (v >> 3) & 1 ? '1' : '0',
               (v >> 2) & 1 ? '1' : '0',
               (v >> 1) & 1 ? '1' : '0',
               (v >> 0) & 1 ? '1' : '0',
               (i + 1 < t->in_queue_size) ? " " : "");
    }
    printf("]\n");
    return 0;
}

/* ==========================================================================
 *  Ручной ввод
 * ========================================================================== */
static int td4_parse_binary(const char *line, uint8_t *out_byte) {
    char clean[16]; int n = 0;
    for (const char *p = line; *p; p++) {
        if (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') continue;
        if (*p == '0' || *p == '1') { if (n >= 8) return 0; clean[n++] = *p; }
        else return 0;
    }
    if (n != 8) return 0;
    uint8_t v = 0;
    for (int i = 0; i < 8; i++) v = (uint8_t)((v << 1) | (clean[i] - '0'));
    *out_byte = v; return 1;
}

static void td4_manual_mode(td4_t *t) {
    char line[256];
    printf("\n=== РУЧНОЙ ВВОД ===\n");
    while (1) {
        printf("td4> "); fflush(stdout);
        if (!fgets(line, sizeof(line), stdin)) return;
        if (line[0] == ':') {
            char cmd[32] = {0}, arg[128] = {0};
            sscanf(line + 1, "%31s %127[^\n]", cmd, arg);
            if (!strcmp(cmd, "quit")) { printf("Выход.\n"); exit(0); }
            else if (!strcmp(cmd, "menu")) return;
            else if (!strcmp(cmd, "state")) td4_print_state(t);
            else if (!strcmp(cmd, "rom")) td4_print_rom(t);
            else if (!strcmp(cmd, "reset")) { td4_reset_state(t); td4_print_state(t); }
            else if (!strcmp(cmd, "run")) td4_run_program(t, arg[0] ? atoi(arg) : 16, 0);
            else if (!strcmp(cmd, "step")) td4_run_program(t, arg[0] ? atoi(arg) : 1, 1);
            else if (!strcmp(cmd, "in")) td4_parse_in_command(t, arg);
            else if (!strcmp(cmd, "in-")) { t->in_queue_size = 0; t->in_queue_pos = 0; printf("Очередь IN очищена.\n"); }
            else printf("Неизвестная: %s\n", cmd);
            continue;
        }
        uint8_t ins = 0;
        if (!td4_parse_binary(line, &ins)) { printf("Ошибка: 8 бит.\n"); continue; }
        uint16_t pc = td4_get_pc(t);
        t->rom[pc] = ins;
        td4_step(t, NULL, NULL);
        td4_print_state(t);
    }
}

/* ==========================================================================
 *  Консоль
 * ========================================================================== */
static int td4_file_mode_console(td4_t *t) {
    printf("\nКоманды: :run [N] [step]  :step [N]  :state  :rom  :pc  :reset  :load  :in  :in-  :menu  :quit\n");
    printf("Формат :in: 4 бита (например 0001 0010) или hex (1 2)\n\n");
    char line[256];
    while (1) {
        printf("td4> "); fflush(stdout);
        if (!fgets(line, sizeof(line), stdin)) return 0;
        if (line[0] != ':') { printf("Только ':'-команды.\n"); continue; }
        char cmd[32] = {0}, arg[256] = {0};
        sscanf(line + 1, "%31s %255[^\n]", cmd, arg);
        if (!strcmp(cmd, "quit")) { printf("Выход.\n"); return -1; }
        else if (!strcmp(cmd, "menu")) { printf("Возврат в меню.\n"); return 0; }
        else if (!strcmp(cmd, "state")) td4_print_state(t);
        else if (!strcmp(cmd, "rom")) td4_print_rom(t);
        else if (!strcmp(cmd, "reset")) { td4_reset_state(t); td4_print_state(t); }
        else if (!strcmp(cmd, "pc")) {
            char *end; long v = strtol(arg, &end, 16);
            if (end && !*end && v >= 0 && v <= 255) { td4_set_pc(t, v); td4_print_state(t); }
        }
        else if (!strcmp(cmd, "run")) {
            int n = 16, step_mode = 0;
            char a1[32] = {0}, a2[32] = {0};
            sscanf(arg, "%31s %31s", a1, a2);
            if (a1[0]) {
                if (!strcmp(a1, "step")) step_mode = 1;
                else { n = atoi(a1); if (n <= 0) n = 16; if (!strcmp(a2, "step")) step_mode = 1; }
            }
            td4_run_program(t, n, step_mode);
        }
        else if (!strcmp(cmd, "step")) td4_run_program(t, arg[0] ? atoi(arg) : 1, 1);
        else if (!strcmp(cmd, "load")) {
            if (arg[0] && td4_load_file_auto(t, arg) == 0) {
                td4_print_rom(t); td4_print_state(t);
            }
        }
        else if (!strcmp(cmd, "in")) td4_parse_in_command(t, arg);
        else if (!strcmp(cmd, "in-")) { t->in_queue_size = 0; t->in_queue_pos = 0; printf("Очередь IN очищена.\n"); }
        else printf("Неизвестная: %s\n", cmd);
    }
}

static int td4_interactive_menu_once(td4_t *t) {
    printf("|========================================|\n");
    printf("|            TD-4 EXTENDED (M)           |\n");
    printf("|========================================|\n");
    printf("|  1 — .hex (текстовый)                  |\n");
    printf("|  2 — .bin (бинарный)                   |\n");
    printf("|  3 — .txt (hex/bin/asm вперемешку)     |\n");
    printf("|  4 — ручной ввод                       |\n");
    printf("|  5 — .asm (ассемблер)                  |\n");
    printf("|>--------------------------------------<|\n");
    printf("|  0 — выход                             |\n");
    printf("|========================================|\n");
    printf("|  Выбор==> "); fflush(stdout);
    char line[256];
    if (!fgets(line, sizeof(line), stdin)) return 0;
    int choice = atoi(line);

    if (choice >= 1 && choice <= 3) {
        const char *kind = (choice == 1) ? ".hex" : (choice == 2) ? ".bin" : ".txt";
        printf("Имя %s: ", kind); fflush(stdout);
        if (!fgets(line, sizeof(line), stdin)) return 0;
        size_t len = strlen(line);
        while (len > 0 && (line[len-1] == '\n' || line[len-1] == '\r')) line[--len] = '\0';
        if (!len) { printf("Не задано.\n"); return 1; }
        int ok;
        if (choice == 1) ok = (td4_load_hex_file(t, line) == 0);
        else if (choice == 2) ok = (td4_load_bin_file(t, line) == 0);
        else ok = (td4_load_txt_file(t, line) == 0);
        if (!ok) { fprintf(stderr, "Не удалось.\n"); return 1; }
        td4_print_rom(t); td4_print_state(t);
        int r = td4_file_mode_console(t);
        if (r < 0) return 0;
    } else if (choice == 4) {
        td4_manual_mode(t);
    } else if (choice == 5) {
        printf("Имя .asm: "); fflush(stdout);
        if (!fgets(line, sizeof(line), stdin)) return 0;
        size_t len = strlen(line);
        while (len > 0 && (line[len-1] == '\n' || line[len-1] == '\r')) line[--len] = '\0';
        if (!len) { printf("Не задано.\n"); return 1; }
        FILE *in = fopen(line, "rb");
        if (!in) { fprintf(stderr, "Cannot open.\n"); return 1; }
        if (td4_asm(t, in, stderr) < 0) { fclose(in); fprintf(stderr, "Ошибка.\n"); return 1; }
        fclose(in);
        printf("OK.\n");
        td4_print_rom(t); td4_print_state(t);
        int r = td4_file_mode_console(t);
        if (r < 0) return 0;
    } else {
        printf("Выход.\n"); return 0;
    }
    return 1;
}

static void td4_interactive_menu(td4_t *t) {
    while (td4_interactive_menu_once(t)) printf("\n");
}

/* ==========================================================================
 *  main
 * ========================================================================== */
int main(int argc, char **argv) {
    td4_t td4 = {0}, *t = &td4;

    if (argc < 2) { td4_interactive_menu(t); return 0; }
    if (argc < 3) {
        fprintf(stderr, "Usage: %s hex|bin|txt|asm|auto FILE #steps?\n", argv[0]);
        return 1;
    }
    const char *mode = argv[1];
    const char *fname = argv[2];

    if (!strcmp(mode, "hex")) { if (td4_load_hex_file(t, fname) != 0) return 1; }
    else if (!strcmp(mode, "bin")) { if (td4_load_bin_file(t, fname) != 0) return 1; }
    else if (!strcmp(mode, "txt")) { if (td4_load_txt_file(t, fname) != 0) return 1; }
    else if (!strcmp(mode, "auto")) { if (td4_load_file_auto(t, fname) != 0) return 1; }
    else if (!strcmp(mode, "asm")) {
        FILE *in = fopen_or_die(fname, "rb");
        if (td4_asm(t, in, stderr) < 0) { fclose(in); return 1; }
        fclose(in);
    } else {
        fprintf(stderr, "Unknown mode '%s'\n", mode);
        return 1;
    }

    const int steps = argc > 3 ? atoi(argv[3]) : 0;
    for (int s = 0; !steps || s < steps; s++)
        if (td4_step(t, stdin, stdout) < 0) break;
    return 0;
}
