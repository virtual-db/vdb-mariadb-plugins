/* cond.cc: pushed conditions (product doc 08 §7.1, §7.2). mariadbd hands
   the engine each table's condition once the plan is made (cond_push). Each
   AND part on this table alone is written as SQL when it is made only of
   comparisons, IN, BETWEEN, IS NULL, LIKE, AND, OR and NOT over the table's
   columns and constants. A constant is sent as the value mariadbd computed,
   with its character set introducer and the collation mariadbd compares with,
   so the Source never evaluates it in its own session. Any other part is left
   out. The whole condition is returned as the remainder: mariadbd re-checks
   every row, the pushed text only narrows the Source read. Which parts reach
   the Source is decided in Go (vdb-mysql-engine/internal/pushdown). */
#include <string>

#include "storage/ha_vdb.h"

#include "item.h"
#include "item_cmpfunc.h"
#include "my_decimal.h"
#include "sql_class.h"
#include "table.h"

namespace {

std::string hex(const char *p, size_t n) {
  static const char d[] = "0123456789abcdef";
  std::string out;
  out.reserve(n * 2);
  for (size_t i = 0; i < n; i++) {
    out.push_back(d[(static_cast<unsigned char>(p[i]) >> 4) & 15]);
    out.push_back(d[static_cast<unsigned char>(p[i]) & 15]);
  }
  return out;
}

/* A constant's value as a literal. cmp is the collation of the comparison, or
   nullptr when the comparison is not one of strings. */
bool literal(Item *it, const CHARSET_INFO *cmp, std::string *out) {
  switch (it->result_type()) {
    case INT_RESULT: {
      const longlong x = it->val_int();
      if (it->null_value)
        *out += "NULL";
      else if (it->unsigned_flag)
        *out += std::to_string(static_cast<ulonglong>(x));
      else
        *out += std::to_string(x);
      return true;
    }
    case DECIMAL_RESULT: {
      my_decimal d;
      const my_decimal *dp = it->val_decimal(&d);
      if (it->null_value || dp == nullptr) {
        *out += "NULL";
        return true;
      }
      StringBuffer<DECIMAL_MAX_STR_LENGTH + 1> t;
      if (dp->to_string(&t)) return false;
      out->append(t.ptr(), t.length());
      return true;
    }
    case STRING_RESULT: {
      StringBuffer<MAX_FIELD_WIDTH> buf(&my_charset_bin);
      const String *s = it->val_str(&buf);
      if (it->null_value || s == nullptr) {
        *out += "NULL";
        return true;
      }
      const CHARSET_INFO *cs = s->charset();
      /* Another character set than the comparison's would make the Source
         convert, and maybe choose another collation. */
      if (cmp != nullptr && !my_charset_same(cs, cmp)) return false;
      *out += std::string("_") + cs->cs_name.str + " X'" + hex(s->ptr(), s->length()) + "'";
      if (cmp != nullptr && cmp != &my_charset_bin) *out += std::string(" COLLATE ") + cmp->coll_name.str;
      return true;
    }
    default:
      return false;  // FLOAT and DOUBLE are never pushed
  }
}

/* Whether a comparison of these operands is one of strings: then the literals
   must name the collation mariadbd compares with. */
bool compares_strings(Item **args, uint n) {
  for (uint i = 0; i < n; i++)
    if (args[i]->cmp_type() != STRING_RESULT) return false;
  return true;
}

class Writer {
 public:
  explicit Writer(TABLE *t) : table(t) {}

  bool cond(Item *it, std::string *out) {
    if (it->type() == Item::COND_ITEM) {
      auto *c = static_cast<Item_cond *>(it);
      const char *op = c->functype() == Item_func::COND_AND_FUNC ? " and " : " or ";
      if (c->functype() != Item_func::COND_AND_FUNC && c->functype() != Item_func::COND_OR_FUNC) return false;
      List_iterator_fast<Item> li(*c->argument_list());
      *out += "(";
      bool first = true;
      while (Item *a = li++) {
        if (!first) *out += op;
        first = false;
        if (!cond(a, out)) return false;
      }
      *out += ")";
      return true;
    }
    if (it->type() != Item::FUNC_ITEM) return false;
    auto *f = dynamic_cast<Item_bool_func *>(it);
    if (f == nullptr) return false;
    Item **args = f->arguments();
    const uint n = f->argument_count();
    const CHARSET_INFO *cmp = compares_strings(args, n) ? f->compare_collation() : nullptr;
    switch (f->functype()) {
      case Item_func::EQ_FUNC:
        return binary(args, " = ", cmp, out);
      case Item_func::EQUAL_FUNC:
        return binary(args, " <=> ", cmp, out);
      case Item_func::NE_FUNC:
        return binary(args, " <> ", cmp, out);
      case Item_func::LT_FUNC:
        return binary(args, " < ", cmp, out);
      case Item_func::LE_FUNC:
        return binary(args, " <= ", cmp, out);
      case Item_func::GE_FUNC:
        return binary(args, " >= ", cmp, out);
      case Item_func::GT_FUNC:
        return binary(args, " > ", cmp, out);
      case Item_func::ISNULL_FUNC:
      case Item_func::ISNOTNULL_FUNC:
        if (n != 1) return false;
        *out += "(";
        if (!operand(args[0], nullptr, out)) return false;
        *out += f->functype() == Item_func::ISNULL_FUNC ? " is null)" : " is not null)";
        return true;
      case Item_func::NOT_FUNC:
        *out += "(not ";
        if (n != 1 || !cond(args[0], out)) return false;
        *out += ")";
        return true;
      case Item_func::BETWEEN:
        if (n != 3) return false;
        *out += "(";
        if (!operand(args[0], cmp, out)) return false;
        *out += static_cast<Item_func_opt_neg *>(f)->negated ? " not between " : " between ";
        if (!operand(args[1], cmp, out)) return false;
        *out += " and ";
        if (!operand(args[2], cmp, out)) return false;
        *out += ")";
        return true;
      case Item_func::IN_FUNC:
        if (n < 2 || args[0]->cols() != 1) return false;
        *out += "(";
        if (!operand(args[0], cmp, out)) return false;
        *out += static_cast<Item_func_opt_neg *>(f)->negated ? " not in (" : " in (";
        for (uint i = 1; i < n; i++) {
          if (i > 1) *out += ", ";
          if (!operand(args[i], cmp, out)) return false;
        }
        *out += "))";
        return true;
      case Item_func::LIKE_FUNC: {
        /* Only the default escape character: the Source's sql_mode decides
           how an ESCAPE clause reads. */
        auto *l = static_cast<Item_func_like *>(f);
        if (cmp == nullptr || l->escape != '\\') return false;
        *out += "(";
        if (!operand(args[0], cmp, out)) return false;
        *out += l->get_negated() ? " not like " : " like ";
        if (!operand(args[1], cmp, out)) return false;
        *out += ")";
        return true;
      }
      default:
        return false;
    }
  }

 private:
  TABLE *table;

  bool binary(Item **args, const char *op, const CHARSET_INFO *cmp, std::string *out) {
    if (args[0]->cols() != 1 || args[1]->cols() != 1) return false;
    *out += "(";
    if (!operand(args[0], cmp, out)) return false;
    *out += op;
    if (!operand(args[1], cmp, out)) return false;
    *out += ")";
    return true;
  }

  bool operand(Item *it, const CHARSET_INFO *cmp, std::string *out) {
    Item *real = it->real_item();
    if (real->type() == Item::FIELD_ITEM && static_cast<Item_field *>(real)->field->table == table) {
      out->push_back('`');
      for (const char *p = static_cast<Item_field *>(real)->field->field_name.str; *p; p++) {
        if (*p == '`') out->push_back('`');
        out->push_back(*p);
      }
      out->push_back('`');
      return true;
    }
    if (!it->const_item() || it->is_expensive() || it->with_subquery() || it->with_sp_var()) return false;
    return literal(it, cmp, out);
  }
};

void collect(TABLE *t, Item *it, std::string *out) {
  if (it->type() == Item::COND_ITEM && static_cast<Item_cond *>(it)->functype() == Item_func::COND_AND_FUNC) {
    List_iterator_fast<Item> li(*static_cast<Item_cond *>(it)->argument_list());
    while (Item *a = li++) collect(t, a, out);
    return;
  }
  std::string part;
  if (!Writer(t).cond(it, &part)) return;
  if (!out->empty()) out->append(" and ");
  out->append(part);
}

}  // namespace

const COND *ha_vdb_mariadb_storage::cond_push(const COND *cond) {
  pushed.clear();
  if (cond != nullptr) collect(table, const_cast<COND *>(cond), &pushed);
  return cond;
}
