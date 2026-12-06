/**
 * @file aesd-circular-buffer.c
 * @brief Functions and data related to a circular buffer imlementation
 *
 * @author Dan Walkes
 * @date 2020-03-01
 * @copyright Copyright (c) 2020
 *
 */

#ifdef __KERNEL__
#include <linux/string.h>
#else
#include <string.h>
#endif

#include "aesd-circular-buffer.h"

/**
 * @param buffer the buffer to search for corresponding offset.  Any necessary locking must be performed by caller.
 * @param char_offset the position to search for in the buffer list, describing the zero referenced
 *      character index if all buffer strings were concatenated end to end
 * @param entry_offset_byte_rtn is a pointer specifying a location to store the byte of the returned aesd_buffer_entry
 *      buffptr member corresponding to char_offset.  This value is only set when a matching char_offset is found
 *      in aesd_buffer.
 * @return the struct aesd_buffer_entry structure representing the position described by char_offset, or
 * NULL if this position is not available in the buffer (not enough data is written).
 */
struct aesd_buffer_entry *aesd_circular_buffer_find_entry_offset_for_fpos(struct aesd_circular_buffer *buffer,
            size_t char_offset, size_t *entry_offset_byte_rtn )
{
    /**
    * TODO: implement per description
    */
    if (!buffer ||
        buffer->in_offs >= AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED ||
        buffer->out_offs >= AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED ||
        (buffer->full && buffer->in_offs != buffer->out_offs)) {
        return NULL;
    }
    //  Search through the circular buffer for the entry containing the character offset
    size_t current_offset = 0;
    // loop over the entries in the circular buffer starting from out_offs and check if the char_offset falls within the current entry's range
    for (size_t i = 0; i < AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED; i++) {
        struct aesd_buffer_entry *entry = &buffer->entry[(buffer->out_offs + i) % AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED];
        if (entry->size == 0) {
            // If the entry size is 0, it means we have reached the end of valid entries, so we should stop searching
            // and exit the loop
            break;
        }
        if (!entry->buffptr) {
            return NULL;
        }
        if (char_offset >= current_offset &&
            char_offset - current_offset < entry->size) {
            if (entry_offset_byte_rtn) {
                // calculate the byte offset zero based within the entry corresponding to the character offset
                *entry_offset_byte_rtn = char_offset - current_offset;
            }
            // successfully found the entry containing the character offset
            return entry;
        }
        if (entry->size > (size_t)-1 - current_offset) {
            return NULL;
        }
        current_offset += entry->size;
    }
    //failed to find an entry containing the character offset
    return NULL;
}

/**
* Adds entry @param add_entry to @param buffer in the location specified in buffer->in_offs.
* If the buffer was already full, overwrites the oldest entry and advances buffer->out_offs to the
* new start location.
* Any necessary locking must be handled by the caller
* Any memory referenced in @param add_entry must be allocated by and/or must have a lifetime managed by the caller.
*/
void aesd_circular_buffer_add_entry(struct aesd_circular_buffer *buffer, const struct aesd_buffer_entry *add_entry)
{
    /**
    * TODO: implement per description
    */
    if (!buffer || !add_entry || !add_entry->buffptr || add_entry->size == 0 ||
        buffer->in_offs >= AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED ||
        buffer->out_offs >= AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED ||
        (buffer->full && buffer->in_offs != buffer->out_offs)) {
        return;
    }
    // Add the entry to the buffer at the current in_offs location
    buffer->entry[buffer->in_offs] = *add_entry;
    // If the buffer was not full and in_offs wrapped around to out_offs, it means the buffer is now full
    buffer->in_offs = (buffer->in_offs + 1) % AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED;
    // If the buffer was full, advance out_offs to the new start location
    if (buffer->full) {
        buffer->out_offs = (buffer->out_offs + 1) % AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED;
    }
    // Update the full flag
    buffer->full = (buffer->in_offs == buffer->out_offs);
}

/**
* Initializes the circular buffer described by @param buffer to an empty struct
*/
void aesd_circular_buffer_init(struct aesd_circular_buffer *buffer)
{
    if (!buffer) {
        return;
    }
    memset(buffer,0,sizeof(struct aesd_circular_buffer));
}
