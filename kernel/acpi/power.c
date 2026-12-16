/* ACPI S5 shutdown and system reset. */
#include <acpi/acpi.h>
#include <acpi/power.h>
#include <devices/io.h>
#include <devices/pit.h>
#include <utilities/errno.h>
#include <utilities/log.h>
#include <utilities/string.h>

#define ACPI_SIG_FADT "FACP"
#define ACPI_SIG_DSDT "DSDT"

/* PM1 control register bits. */
#define ACPI_SCI_EN       (1u << 0)
#define ACPI_SLP_TYP_SHIFT 10
#define ACPI_SLP_TYP_MASK (7u << ACPI_SLP_TYP_SHIFT)
#define ACPI_SLP_EN       (1u << 13)

/* FADT feature flags. */
#define ACPI_RESET_SUPPORTED (1u << 10)
#define ACPI_HW_REDUCED      (1u << 20)

/* FADT byte offsets, including the SDT header. */
#define FADT_DSDT         40
#define FADT_SMI_CMD      48
#define FADT_ACPI_ENABLE  52
#define FADT_PM1A_CNT     64
#define FADT_PM1B_CNT     68
#define FADT_PM1_CNT_LEN  89
#define FADT_FLAGS        112
#define FADT_RESET_REG    116
#define FADT_RESET_VALUE  128
#define FADT_X_DSDT       140
#define FADT_X_PM1A_CNT   172
#define FADT_X_PM1B_CNT   184

#define ACPI_ADDRESS_MEMORY 0
#define ACPI_ADDRESS_IO     1

/* AML opcodes required for static _S5 packages. */
#define AML_ZERO_OP      0x00
#define AML_ONE_OP       0x01
#define AML_NAME_OP      0x08
#define AML_BYTE_PREFIX  0x0a
#define AML_WORD_PREFIX  0x0b
#define AML_DWORD_PREFIX 0x0c
#define AML_QWORD_PREFIX 0x0e
#define AML_PACKAGE_OP   0x12
#define AML_ROOT_PREFIX  0x5c

/* ACPI register descriptor; addresses may refer to I/O or memory. */
struct PACKED acpi_gas {
  u8 address_space;
  u8 bit_width;
  u8 bit_offset;
  u8 access_size;
  u64 address;
};

_Static_assert(sizeof(struct acpi_gas) == 12,
               "Invalid ACPI GAS size");

static struct {
  u16 pm1a;
  u16 pm1b;

  u16 smi_cmd;
  u8 acpi_enable;

  u8 slp_typ_a;
  u8 slp_typ_b;

  struct acpi_gas reset_reg;
  u8 reset_value;

  int shutdown_supported;
  int reset_supported;
} power;

/* FADT fields vary by revision; bounds-check every read. */
static int table_read(const struct acpi_sdt_header *table,
                      usize offset, void *out, usize size) {
  if (offset > table->length ||
      size > table->length - offset)
    return -1;

  memcpy(out, (const u8 *)table + offset, size);
  return 0;
}

static u8 table_u8(const struct acpi_sdt_header *table,
                   usize offset) {
  u8 value = 0;
  table_read(table, offset, &value, sizeof(value));
  return value;
}

static u32 table_u32(const struct acpi_sdt_header *table,
                     usize offset) {
  u32 value = 0;
  table_read(table, offset, &value, sizeof(value));
  return value;
}

static u64 table_u64(const struct acpi_sdt_header *table,
                     usize offset) {
  u64 value = 0;
  table_read(table, offset, &value, sizeof(value));
  return value;
}

static int read_pm1_port(
    const struct acpi_sdt_header *fadt,
    usize legacy_offset, usize extended_offset,
    u16 *port) {
  struct acpi_gas gas = {0};

  table_read(fadt, extended_offset, &gas, sizeof(gas));

  u64 address;

  /* Prefer extended register descriptors when present. */
  if (gas.address) {
    if (gas.address_space != ACPI_ADDRESS_IO ||
        gas.bit_offset != 0 ||
        gas.bit_width != 16 ||
        (gas.access_size != 0 && gas.access_size != 2))
      return -1;

    address = gas.address;
  } else {
    address = table_u32(fadt, legacy_offset);
  }

  /* A word access must fit inside the x86 I/O space. */
  if (address > 0xfffe)
    return -1;

  *port = (u16)address;
  return 0;
}

/* PkgLength includes its own encoded length, occupying 1-4 bytes. */
static int aml_pkg_length(const u8 **cursor,
                          const u8 *end, u32 *length) {
  const u8 *p = *cursor;

  if (p >= end)
    return -1;

  u8 lead   = *p++;
  u8 follow = lead >> 6;

  if ((usize)(end - p) < follow)
    return -1;

  u32 value;

  if (follow == 0) {
    value = lead & 0x3f;
  } else {
    /* Multi-byte lengths use four low bits; bits 4-5 are reserved. */
    if (lead & 0x30)
      return -1;

    value = lead & 0x0f;

    for (u8 i = 0; i < follow; i++)
      value |= (u32)(*p++) << (4 + i * 8);
  }

  *cursor = p;
  *length = value;

  return 0;
}

/* Decode literal integers without evaluating AML expressions. */
static int aml_integer(const u8 **cursor,
                       const u8 *end, u64 *value) {
  const u8 *p = *cursor;

  if (p >= end)
    return -1;

  usize bytes = 0;

  switch (*p++) {
  case AML_ZERO_OP:
    *value = 0;
    break;

  case AML_ONE_OP:
    *value = 1;
    break;

  case AML_BYTE_PREFIX:
    bytes = 1;
    break;

  case AML_WORD_PREFIX:
    bytes = 2;
    break;

  case AML_DWORD_PREFIX:
    bytes = 4;
    break;

  case AML_QWORD_PREFIX:
    bytes = 8;
    break;

  default:
    return -1;
  }

  if (bytes) {
    if ((usize)(end - p) < bytes)
      return -1;

    *value = 0;

    for (usize i = 0; i < bytes; i++)
      *value |= (u64)(*p++) << (i * 8);
  }

  *cursor = p;
  return 0;
}

/* Heuristic static AML scan, not a full namespace interpreter. */
static int aml_find_s5(const struct acpi_sdt_header *dsdt,
                       u8 *type_a, u8 *type_b) {
  const u8 *start = (const u8 *)dsdt + sizeof(*dsdt);
  const u8 *end   = (const u8 *)dsdt + dsdt->length;

  int found = 0;

  for (const u8 *p = start; p < end; p++) {
    if (*p != AML_NAME_OP)
      continue;

    const u8 *q = p + 1;

    /* Accept an explicit root namespace prefix. */
    if (q < end && *q == AML_ROOT_PREFIX)
      q++;

    if ((usize)(end - q) < 6)
      continue;

    if (memcmp(q, "_S5_", 4) != 0)
      continue;

    q += 4;

    if (*q++ != AML_PACKAGE_OP)
      continue;

    const u8 *pkg_start = q;
    u32 pkg_length;

    if (aml_pkg_length(&q, end, &pkg_length) != 0)
      continue;

    if (pkg_length > (usize)(end - pkg_start))
      continue;

    /* Package length is relative to the length field itself. */
    const u8 *pkg_end = pkg_start + pkg_length;

    if (q >= pkg_end)
      continue;

    u8 elements = *q++;

    if (elements < 2)
      continue;

    u64 a, b;

    if (aml_integer(&q, pkg_end, &a) != 0 ||
        aml_integer(&q, pkg_end, &b) != 0)
      continue;

    /* SLP_TYP is a three-bit hardware field. */
    if (a > 7 || b > 7)
      continue;

    /* Reject ambiguous matches. */
    if (found)
      return -1;

    *type_a = (u8)a;
    *type_b = (u8)b;
    found = 1;
  }

  return found ? 0 : -1;
}

int acpi_power_init(void) {
  memset(&power, 0, sizeof(power));

  const struct acpi_sdt_header *fadt =
      acpi_find_table(ACPI_SIG_FADT, 0);

  if (!fadt) {
    log_write("ACPI: no FADT found", KERNEL, LOG_WARN);
    return -ENODEV;
  }

  u32 flags = table_u32(fadt, FADT_FLAGS);

  /* Reset support does not depend on S5 availability. */
  if (flags & ACPI_RESET_SUPPORTED) {
    if (table_read(fadt, FADT_RESET_REG,
                   &power.reset_reg,
                   sizeof(power.reset_reg)) == 0 &&
        table_read(fadt, FADT_RESET_VALUE,
                   &power.reset_value, 1) == 0) {
      power.reset_supported =
          power.reset_reg.address_space == ACPI_ADDRESS_IO &&
          power.reset_reg.address != 0 &&
          power.reset_reg.address <= 0xffff &&
          power.reset_reg.bit_width == 8 &&
          power.reset_reg.bit_offset == 0 &&
          (power.reset_reg.access_size == 0 ||
           power.reset_reg.access_size == 1);
    }
  }

  if (power.reset_supported)
    log_write("ACPI: reset available", KERNEL, LOG_INFO);

  if (flags & ACPI_HW_REDUCED) {
    log_write("ACPI: hardware-reduced S5 unsupported",
              KERNEL, LOG_WARN);
    return -ENOSYS;
  }

  if (table_u8(fadt, FADT_PM1_CNT_LEN) != 2)
    return -ENOSYS;

  if (read_pm1_port(fadt, FADT_PM1A_CNT,
                    FADT_X_PM1A_CNT, &power.pm1a) != 0 ||
      read_pm1_port(fadt, FADT_PM1B_CNT,
                    FADT_X_PM1B_CNT, &power.pm1b) != 0 ||
      !power.pm1a)
    return -ENOSYS;

  u32 smi = table_u32(fadt, FADT_SMI_CMD);

  if (smi > 0xffff)
    return -ENOSYS;

  power.smi_cmd     = (u16)smi;
  power.acpi_enable = table_u8(fadt, FADT_ACPI_ENABLE);

  /* Prefer the ACPI 2.0+ 64-bit DSDT address. */
  u64 dsdt_phys = table_u64(fadt, FADT_X_DSDT);

  if (!dsdt_phys)
    dsdt_phys = table_u32(fadt, FADT_DSDT);

  const struct acpi_sdt_header *dsdt =
      acpi_table_at(dsdt_phys, ACPI_SIG_DSDT);

  if (!dsdt) {
    log_write("ACPI: invalid DSDT", KERNEL, LOG_WARN);
    return -ENODEV;
  }

  if (aml_find_s5(dsdt, &power.slp_typ_a,
                  &power.slp_typ_b) != 0) {
    log_write("ACPI: unable to resolve _S5",
              KERNEL, LOG_WARN);
    return -ENOSYS;
  }

  power.shutdown_supported = 1;

  log_write_hex("ACPI: PM1a control =",
                power.pm1a, KERNEL, LOG_INFO);

  log_write_hex("ACPI: PM1b control =",
                power.pm1b, KERNEL, LOG_INFO);

  log_write_int("ACPI: S5 type A =",
                power.slp_typ_a, KERNEL, LOG_INFO);

  log_write_int("ACPI: S5 type B =",
                power.slp_typ_b, KERNEL, LOG_INFO);

  log_write("ACPI: S5 shutdown available",
            KERNEL, LOG_INFO);

  return 0;
}

static int acpi_enable_mode(void) {
  if (inw(power.pm1a) & ACPI_SCI_EN)
    return 0;

  if (!power.smi_cmd || !power.acpi_enable)
    return -ENOSYS;

  /* Request ACPI mode from the platform firmware. */
  outb(power.smi_cmd, power.acpi_enable);

  for (int i = 0; i < 3000; i++) {
    if (inw(power.pm1a) & ACPI_SCI_EN)
      return 0;

    pit_delay_ms(1);
  }

  log_write("ACPI: enable timed out",
            KERNEL, LOG_ERROR);

  return -ETIMEDOUT;
}

int acpi_shutdown(void) {
  if (!power.shutdown_supported)
    return -ENOSYS;

  int rc = acpi_enable_mode();

  if (rc != 0)
    return rc;

  u16 a = inw(power.pm1a);
  u16 b = 0;

  a &= ~(ACPI_SLP_TYP_MASK | ACPI_SLP_EN);
  a |= (u16)power.slp_typ_a << ACPI_SLP_TYP_SHIFT;

  if (power.pm1b) {
    b = inw(power.pm1b);
    b &= ~(ACPI_SLP_TYP_MASK | ACPI_SLP_EN);
    b |= (u16)power.slp_typ_b << ACPI_SLP_TYP_SHIFT;
  }

  log_write("ACPI: entering S5", KERNEL, LOG_INFO);

  /* Program both sleep types before asserting SLP_EN. */
  outw(power.pm1a, a);

  if (power.pm1b)
    outw(power.pm1b, b);

  outw(power.pm1a, a | ACPI_SLP_EN);

  if (power.pm1b)
    outw(power.pm1b, b | ACPI_SLP_EN);

  /* Successful poweroff never returns. */
  pit_delay_ms(1000);

  log_write("ACPI: S5 transition failed",
            KERNEL, LOG_ERROR);

  return -EIO;
}

int acpi_reboot(void) {
  if (!power.reset_supported)
    return -ENOSYS;

  log_write("ACPI: resetting system",
            KERNEL, LOG_INFO);

  outb((u16)power.reset_reg.address,
       power.reset_value);

  pit_delay_ms(1000);

  log_write("ACPI: reset failed",
            KERNEL, LOG_ERROR);

  return -EIO;
}
