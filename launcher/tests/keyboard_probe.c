#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>
#include "keyboard_input_codes.h"
enum key_type {Pad,Code,Mod,Copy,Layout,BackLayer,NextLayer,Compose,EndRow,Last};
enum key_modifier_type {NoMod=0,Shift=1,CapsLock=2,Ctrl=4,Alt=8,Super=64,AltGr=128};
struct layout;
struct key { const char *label,*shift_label; double width; enum key_type type;
 uint32_t code; struct layout *layout; uint32_t code_mod; uint8_t scheme;
 bool reset_mod; uint32_t x,y,w,h; };
struct layout {struct key *keys; const char *keymap_name,*name; bool abc; uint32_t keyheight;};
#include "layout.mobintl.h"
static void quoted(const char *s) {
 putchar('"');
 for (;*s;s++) {if (*s=='"'||*s=='\\') putchar('\\');putchar(*s);}
 putchar('"');
}
int main(void) {
 putchar('{'); bool first=true;
 for (int i=0;i<NumLayouts;i++) {
  if (!layouts[i].name) continue;
  if (!first) putchar(','); first=false;
  quoted(layouts[i].name);printf(":[");bool fk=true;
  for (struct key *k=layouts[i].keys;k->type!=Last;k++) {
   if (!fk) putchar(',');fk=false;
   printf("{\"label\":");quoted(k->label);
   printf(",\"shift_label\":");quoted(k->shift_label);
   printf(",\"width\":%g,\"type\":%d,\"code\":%u,\"shift_code\":%u,\"reset\":%s,\"target\":",
    k->width,k->type,k->code,k->code_mod,k->reset_mod?"true":"false");
   quoted(k->layout && k->layout->name ? k->layout->name : "");putchar('}');
  }
  putchar(']');
 }
 puts("}");return 0;
}
