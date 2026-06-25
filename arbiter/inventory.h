#ifndef INVENTORY_H
#define INVENTORY_H


#include "shared.h"
#include <pthread.h>


// Item definition: slot size plus the damage bonus it gives.
struct ItemDef {
   int id;
   const char* name;
   int slots;
   int dmg_bonus;
};


// Fixed item table used by the inventory allocator.
static const ItemDef ITEM_TABLE[] = {
   { 1, "Solar Core",     10, 95 },
   { 2, "Lunar Blade",    10, 90 },
   { 3, "Iron Halberd",    7, 55 },
   { 4, "Venom Dagger",    4, 30 },
   { 5, "Thunderstaff",    6, 50 },
   { 6, "Obsidian Axe",    5, 45 },
   { 7, "Frostbow",        6, 48 },
   { 8, "Splinter Stick",  2, 12 },
   { 9, "Eclipse Relic",  20,  0 }
};
static const int ITEM_TABLE_SIZE = 9;








// Search the item table by item ID.
static inline const ItemDef* find_item(int id) {
   for (int i = 0; i < ITEM_TABLE_SIZE; i++)
       if (ITEM_TABLE[i].id == id) return &ITEM_TABLE[i];
   return NULL;
}


// First-fit allocation in the player's 20-slot inventory.
// Returns the starting slot, or -1 if there is no contiguous space.
static inline int inv_add(SharedState* s, int player_id, int item_id) {
   const ItemDef* def = find_item(item_id);
   if (!def) return -1;


   pthread_mutex_lock(&s->inv_mutex);
   int found = -1;


   // Count how many empty slots are available back-to-back.
   int run = 0;
   for (int k = 0; k < INVENTORY_SLOTS; k++) {
       if (!s->inventory[player_id][k].occupied) {
           run++;
           if (run >= def->slots) {
               found = k - def->slots + 1;
               break;
           }
       } else {
           run = 0;
       }
   }


   if (found >= 0) {
       for (int k = 0; k < def->slots; k++) {
           int idx = found + k;
           s->inventory[player_id][idx].occupied  = 1;
           s->inventory[player_id][idx].item_id   = item_id;
           s->inventory[player_id][idx].owner_id  = player_id;
           s->inventory[player_id][idx].span_start = found;
           s->inventory[player_id][idx].span_size  = def->slots;
       }
   }
   pthread_mutex_unlock(&s->inv_mutex);
   return found;
}


// Remove the complete item span that occupies this slot.
static inline int inv_remove(SharedState* s, int player_id, int slot) {
   pthread_mutex_lock(&s->inv_mutex);
   InvSlot* sl = &s->inventory[player_id][slot];
   if (!sl->occupied) {
       pthread_mutex_unlock(&s->inv_mutex);
       return -1;
   }
   int start = sl->span_start;
   int size  = sl->span_size;
   for (int k = 0; k < size; k++) {
       s->inventory[player_id][start + k].occupied  = 0;
       s->inventory[player_id][start + k].item_id   = -1;
       s->inventory[player_id][start + k].span_start = -1;
       s->inventory[player_id][start + k].span_size  = 0;
   }
   pthread_mutex_unlock(&s->inv_mutex);
   return 0;
}


// Move one non-artifact item from active inventory to storage.
static inline int inv_swap_out(SharedState* s, int player_id, int slot) {
   pthread_mutex_lock(&s->inv_mutex);
   InvSlot* sl = &s->inventory[player_id][slot];
   if (!sl->occupied) {
       pthread_mutex_unlock(&s->inv_mutex);
       return -1;
   }
   int item_id = sl->item_id;
   if (item_id == 1 || item_id == 2 || item_id == 9) {
       pthread_mutex_unlock(&s->inv_mutex);
       return -1;
   }
   const ItemDef* def = find_item(item_id);
   if (!def) {
       pthread_mutex_unlock(&s->inv_mutex);
       return -1;
   }


   // find space in storage
   int run = 0, found = -1;
   for (int k = 0; k < STORAGE_SLOTS; k++) {
       if (!s->storage[player_id][k].occupied) {
           run++;
           if (run >= def->slots) { found = k - def->slots + 1; break; }
       } else run = 0;
   }
   if (found < 0) { pthread_mutex_unlock(&s->inv_mutex); return -1; }


   int start = sl->span_start;
   int size  = sl->span_size;


   // copy to storage
   for (int k = 0; k < size; k++) {
       s->storage[player_id][found + k].occupied   = 1;
       s->storage[player_id][found + k].item_id    = item_id;
       s->storage[player_id][found + k].owner_id   = player_id;
       s->storage[player_id][found + k].span_start = found;
       s->storage[player_id][found + k].span_size  = size;
   }
   // free inventory
   for (int k = 0; k < size; k++) {
       s->inventory[player_id][start + k].occupied   = 0;
       s->inventory[player_id][start + k].item_id    = -1;
       s->inventory[player_id][start + k].span_start = -1;
       s->inventory[player_id][start + k].span_size  = 0;
   }
   pthread_mutex_unlock(&s->inv_mutex);
   return 0;
}


static inline int inv_first_weapon_bonus(SharedState* s, int player_id) {
   int weapon_bonus = 0;


   pthread_mutex_lock(&s->inv_mutex);


   for (int k = 0; k < INVENTORY_SLOTS; k++) {
       InvSlot* sl = &s->inventory[player_id][k];


       if (sl->occupied) { // ignore potion
           const ItemDef* def = find_item(sl->item_id);
           if (def) weapon_bonus = def->dmg_bonus;
           break;
       }
   }


   pthread_mutex_unlock(&s->inv_mutex);


   return weapon_bonus;
}


// returns the inventory slot of the strongest weapon, or -1 if none
static inline int inv_best_weapon_slot(SharedState* s, int player_id) {
   int best_slot = -1;
   int best_dmg = -1;


   pthread_mutex_lock(&s->inv_mutex);
   for (int k = 0; k < INVENTORY_SLOTS; k++) {
       InvSlot* sl = &s->inventory[player_id][k];
       if (!sl->occupied) continue;
       if (sl->span_start != k) continue;   // only check the head slot of each weapon


       const ItemDef* def = find_item(sl->item_id);
       if (!def) continue;
       if (def->dmg_bonus <= 0) continue;
       if (def->dmg_bonus > best_dmg) {
           best_dmg = def->dmg_bonus;
           best_slot = k;
       }
   }
   pthread_mutex_unlock(&s->inv_mutex);
   return best_slot;
}












#endif





