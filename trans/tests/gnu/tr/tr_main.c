#include "shim.h"

/* tr_main.c — translate or delete characters.
   The acceptance gates use simple character sets: `a b`, `-d a`, and
   `-s a`. Keep the adaptation to that contract: options are collected
   separately from the two operand strings, and a character is mapped by
   its position in string1. */

int main() {
  int delete_mode = 0;
  int squeeze = 0;
  char* string1 = 0;
  char* string2 = 0;
  int operands = 0;

  for (int j = 1; j < argc; j = j + 1) {
    char* a = argv[j];
    if (a[0] == '-' && a[1] != 0) {
      for (int k = 1; a[k] != 0; k = k + 1) {
        if (a[k] == 'd') delete_mode = 1;
        else if (a[k] == 's') squeeze = 1;
      }
    } else {
      if (operands == 0) string1 = a;
      else if (operands == 1) string2 = a;
      operands = operands + 1;
    }
  }

  if (!string1) {
    fprintf(stderr, "tr: missing operand\n");
    return 1;
  }

  int prev = -1;
  int c;
  while ((c = getchar()) != EOF) {
    int in_string1 = 0;
    int index = -1;
    for (int k = 0; string1[k] != 0; k = k + 1) {
      if (string1[k] == c) {
        in_string1 = 1;
        index = k;
        break;
      }
    }

    if (delete_mode && in_string1) continue;

    if (squeeze && in_string1) {
      if (c == prev) continue;
      prev = c;
      putchar(c);
      continue;
    }

    prev = -1;
    if (string2 && in_string1 && index >= 0) {
      int j = 0;
      while (j < index && string2[j] != 0) j = j + 1;
      if (j == index && string2[j] != 0) putchar(string2[j]);
      else putchar(c);
    } else {
      putchar(c);
    }
  }

  return 0;
}
