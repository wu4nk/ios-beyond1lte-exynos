/*
 * Called with the input queue locked. Preserve transitions; replace only a pending MOVE.
 *
 * A MOVE takes the place of the same finger's MOVE still pending after the last DOWN or UP (of any finger): with two
 * fingers down their MOVEs come in turn (A B A B), and replacing only a trailing MOVE of the same finger kept every
 * one -- each a whole frame of the hand for backboardd, about 500 a second, and two fingers felt slow (b1v191).
 * The replaced MOVE keeps its place in the order; nothing moves past a DOWN or an UP, or a button.
 */
#ifndef HAKIOS_TOUCH_QUEUE_H
#define HAKIOS_TOUCH_QUEUE_H
#include <sys/hakios.input.h>

static inline struct hakios_touch *
hakios_touch_queue_slot(struct hakios_touch *queue, uint32_t capacity, uint32_t *head, uint32_t *tail,
    uint32_t type, uint32_t finger, uint32_t coalesce, uint32_t *replaced)
{
    if (coalesce && type == HAKIOS_TOUCH_MOVE) {
        for (uint32_t at = *tail; at != *head; at--) {
            struct hakios_touch *last = &queue[(at - 1) % capacity];
            if (last->type != HAKIOS_TOUCH_MOVE) {
                break;
            }
            if (last->finger == finger) {
                (*replaced)++;
                return last;
            }
        }
    }
    if (*tail - *head == capacity) (*head)++;
    return &queue[(*tail)++ % capacity];
}
#endif
