/*
uSynergy client -- Implementation for the embedded Synergy client library
Heavily modified from the original version

Copyright (c) 2012 Alex Evans

This software is provided 'as-is', without any express or implied
warranty. In no event will the authors be held liable for any damages
arising from the use of this software.

Permission is granted to anyone to use this software for any purpose,
including commercial applications, and to alter it and redistribute it
freely, subject to the following restrictions:

   1. The origin of this software must not be misrepresented; you must not
   claim that you wrote the original software. If you use this software
   in a product, an acknowledgment in the product documentation would be
   appreciated but is not required.

   2. Altered source versions must be plainly marked as such, and must not be
   misrepresented as being the original software.

   3. This notice may not be removed or altered from any source
   distribution.
*/
#include "uSynergy.h"
#include <stdio.h>
#include <string.h>
#include "sig.h"
#include "xmem.h"
#include "ssp.h"
#include <stdlib.h>
#include "log.h"
#include <inttypes.h>

//---------------------------------------------------------------------------------------------------------------------
//	Internal helpers
//---------------------------------------------------------------------------------------------------------------------


#define PARSE_ERROR() do { logErr("Parsing Error: %s %s:%d", __func__, __FILE__, __LINE__); return; } while (0)
#define REPLY_ERROR() do { logErr("Error in constructing reply: %s %s:%d", __func__, __FILE__, __LINE__); return; } while (0)



/**
@brief Read 32 bit integer in network byte order and convert to native byte order
**/
static uint32_t sNetToNative32(const unsigned char *value)
{
	return ((uint32_t)value[0] << 24) | ((uint32_t)value[1] << 16) |
	       ((uint32_t)value[2] << 8) | value[3];
}



/**
@brief Add string to reply packet
**/
static bool sAddString(uSynergyContext *context, const char *string)
{
	size_t len = strlen(string);
	if (context->m_replyCur - context->m_replyBuffer + len > USYNERGY_REPLY_BUFFER_SIZE)
		return false;
	memcpy(context->m_replyCur, string, len);
	context->m_replyCur += len;
	return true;
}

static bool sAddBin(uSynergyContext *context, const unsigned char *val, size_t len)
{
	if (context->m_replyCur - context->m_replyBuffer + len > USYNERGY_REPLY_BUFFER_SIZE)
		return false;
	memcpy(context->m_replyCur, val, len);
	context->m_replyCur += len;
	return true;
}

/**
@brief Add uint8 to reply packet
**/
static bool sAddUInt8(uSynergyContext *context, uint8_t value)
{
	if (context->m_replyCur - context->m_replyBuffer + sizeof(value) > USYNERGY_REPLY_BUFFER_SIZE)
		return false;
	*context->m_replyCur++ = value;
	return true;
}



/**
@brief Add uint16 to reply packet
**/
static bool sAddUInt16(uSynergyContext *context, uint16_t value)
{
	if (context->m_replyCur - context->m_replyBuffer + sizeof(value) > USYNERGY_REPLY_BUFFER_SIZE)
		return false;
	uint8_t *reply = context->m_replyCur;
	*reply++ = (uint8_t)(value >> 8);
	*reply++ = (uint8_t)value;
	context->m_replyCur = reply;
	return true;
}



/**
@brief Add uint32 to reply packet
**/
static bool sAddUInt32(uSynergyContext *context, uint32_t value)
{
	if (context->m_replyCur - context->m_replyBuffer + sizeof(value) > USYNERGY_REPLY_BUFFER_SIZE)
		return false;
	uint8_t *reply = context->m_replyCur;
	*reply++ = (uint8_t)(value >> 24);
	*reply++ = (uint8_t)(value >> 16);
	*reply++ = (uint8_t)(value >> 8);
	*reply++ = (uint8_t)value;
	context->m_replyCur = reply;
	return true;
}


/**
@brief Mark context as being disconnected
**/
void uSynergyDisconnect(uSynergyContext *context, enum uSynergyError err)
{
	context->m_connected		= false;
	context->m_hasReceivedHello = false;
	context->m_implementation = NULL;
	context->m_infoCurrent = false;
	context->m_isCaptured		= false;
	context->m_receiveOfs = 0;
	context->m_replyCur			= context->m_replyBuffer + 4;
	context->m_sequenceNumber	= 0;
	context->m_protocolMinor = USYNERGY_PROTOCOL_MINOR;
	context->m_lastError = err;
	context->m_clipLimit = USYNERGY_CLIPBOARD_MAX_SIZE;
	context->m_clipDisabled = false;
	for (int id = 0; id < 2; ++id) {
		free(context->m_clipReceive[id].data);
		context->m_clipReceive[id] = (struct uSynergyClipboardReceive){0};
		context->m_clipGrabPending[id] = context->m_clipGrabbed[id];
	}
}

/**
@brief Send reply packet
**/
static bool sSendReply(uSynergyContext *context)
{
	// Set header size
	uint8_t		*reply_buf	= context->m_replyBuffer;
	uint32_t	reply_len	= (uint32_t)(context->m_replyCur - reply_buf);				/* Total size of reply */
	uint32_t	body_len	= reply_len - 4;											/* Size of body */
	bool ret;
	reply_buf[0] = (uint8_t)(body_len >> 24);
	reply_buf[1] = (uint8_t)(body_len >> 16);
	reply_buf[2] = (uint8_t)(body_len >> 8);
	reply_buf[3] = (uint8_t)body_len;

	// Send reply
	ret = context->m_sendFunc(context->m_cookie, context->m_replyBuffer, reply_len);

	// Reset reply buffer write pointer
	context->m_replyCur = context->m_replyBuffer+4;
	return ret;
}


/* mouse callbacks */
static void sSendMouseWheelCallback(uSynergyContext *context, int16_t x, int16_t y)
{
	if (!context->m_mouseWheelCallback)
		return;
	if (context->m_resChanged || !context->m_infoCurrent)
		return;
	context->m_mouseWheelCallback(context->m_cookie, x, y);
}
static void sSendMouseButtonDownCallback(uSynergyContext *context, enum uSynergyMouseButton button)
{
	if (!context->m_mouseButtonDownCallback)
		return;
	context->m_mouseButtonDownCallback(context->m_cookie, button);
}
static void sSendMouseButtonUpCallback(uSynergyContext *context, enum uSynergyMouseButton button)
{
	if (!context->m_mouseButtonUpCallback)
		return;
	context->m_mouseButtonUpCallback(context->m_cookie, button);
}
static void sSendMouseMoveCallback(uSynergyContext *context, bool rel, int16_t x, int16_t y)
{
	if (!context->m_mouseMoveCallback)
		return;
	context->m_mouseMoveCallback(context->m_cookie, rel, x, y);
}

/**
@brief Send screensaver callback
**/
static void sSendScreensaverCallback(uSynergyContext *context, bool state)
{
	if (!context->m_screensaverCallback)
		return;
	context->m_screensaverCallback(context->m_cookie, state);
}

/**
@brief Send keyboard callback when a key has been pressed or released
**/
static void sSendKeyboardCallback(uSynergyContext *context, uint16_t key, uint16_t id, uint16_t modifiers, bool down, bool repeat)
{
	// Skip if no callback is installed
	if (context->m_keyboardCallback == 0L)
		return;

	// Send callback
	context->m_keyboardCallback(context->m_cookie, key, id, modifiers, down, repeat);
}



/**
@brief Send joystick callback
**/
static void sSendJoystickCallback(uSynergyContext *context, uint8_t joyNum)
{
	int8_t *sticks;

	// Skip if no callback is installed
	if (context->m_joystickCallback == 0L)
		return;

	// Send callback
	sticks = context->m_joystickSticks[joyNum];
	context->m_joystickCallback(context->m_cookie, joyNum, context->m_joystickButtons[joyNum], sticks[0], sticks[1], sticks[2], sticks[3]);
}

/**
@brief Send clipboard data
**/
static bool sSendClipboardGrab(uSynergyContext *context, int id)
{
	return sAddString(context, "CCLP") && sAddUInt8(context, id) &&
	       sAddUInt32(context, context->m_sequenceNumber) && sSendReply(context);
}

static bool sSendClipboard(uSynergyContext *context, int id, uint32_t len, const unsigned char *text)
{
	char buffer[128];
	uint32_t pos, chunk_len;
	/* Frame length, command, clipboard ID, sequence, marker, string length. */
	const uint32_t max_length = USYNERGY_REPLY_BUFFER_SIZE - (4 + 4 + 1 + 4 + 1 + 4);

	// Assemble start packet.
	sprintf(buffer, "%" PRIu32, len);
	if (!(sAddString(context, "DCLP") &&
	      sAddUInt8(context, id) &&				/* Clipboard index */
	      sAddUInt32(context, context->m_sequenceNumber) &&
	      sAddUInt8(context, SYN_DATA_START) &&
	      sAddUInt32(context, strlen(buffer)) && 			/* Rest of message size: mark, string size of message */
	      sAddString(context, buffer))) {
		return false;
	}
	if (!sSendReply(context))
		return false;
	// Now we do the chunks.
	for (pos = 0; pos < len; pos += chunk_len) {
		chunk_len = ((len - pos) > max_length) ? max_length : len - pos;
		if (!(sAddString(context, "DCLP") &&
		      sAddUInt8(context, id) &&
		      sAddUInt32(context, context->m_sequenceNumber) &&
		      sAddUInt8(context, SYN_DATA_CHUNK) &&
		      sAddUInt32(context, chunk_len) &&
		      sAddBin(context, text + pos, chunk_len))) {
			return false;
		}
		if (!sSendReply(context))
			return false;
	}
	//And then we're done
	if (!(sAddString(context, "DCLP") &&
	      sAddUInt8(context, id) &&
	      sAddUInt32(context, context->m_sequenceNumber) &&
	      sAddUInt8(context, SYN_DATA_END) &&
	      sAddUInt32(context, 0))) {
		return false;
	}
	return sSendReply(context);
}


/**
@brief Check if the given message contains a valid welcome message, to allow for
barrier compatibility
**/
static char *sImplementations[] = {
	"Barrier",
	"Deskflow",
	"Synergy",
	NULL
};
static char *sIsWelcome(struct sspBuf *msg)
{
	char **i;
	for (i = sImplementations; *i; ++i) {
		if (strlen(*i) > msg->len)
			continue;
		if (memcmp(msg->data, *i, strlen(*i)) == 0) {
			sspSeek(msg, strlen(*i));
			return *i;
		}
	}
	return NULL;
}


static void sReadClipboardOptions(uSynergyContext *context, struct sspBuf *msg)
{
	uint32_t count;
	if (!sspNetU32(msg, &count) || count % 2 || (msg->len - msg->pos) % 4 ||
	    count != (msg->len - msg->pos) / 4)
		return;
	for (; count; count -= 2) {
		uint32_t option, value;
		if (!sspNetU32(msg, &option) || !sspNetU32(msg, &value))
			return;
		if (option == 0x434c5053) { /* CLPS */
			context->m_clipDisabled = value == 0;
		} else if (option == 0x434c535a) { /* CLSZ, in KiB */
			context->m_clipLimit = value > INT32_MAX ? 0 :
				(value >= USYNERGY_CLIPBOARD_MAX_SIZE / 1024
				 ? USYNERGY_CLIPBOARD_MAX_SIZE : value * 1024);
		}
	}
}

static size_t sClipboardWireLimit(const uSynergyContext *context)
{
	const size_t wire = USYNERGY_RFCOMM_TEXT_BYTES + USYNERGY_CLIPBOARD_FORMAT_HEADER_SIZE;
	return context->m_clipTextOnly && wire < context->m_clipLimit ? wire : context->m_clipLimit;
}

static bool sValidClipboardText(const unsigned char *data, size_t size)
{
	if (!size || size > USYNERGY_RFCOMM_TEXT_BYTES)
		return false;
	while (size) {
		unsigned char lead = *data++;
		--size;
		if (!lead)
			return false;
		if (lead < 0x80)
			continue;
		if (lead < 0xc2 || lead > 0xf4)
			return false;
		size_t tails = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
		if (tails > size || (lead == 0xe0 && *data < 0xa0) ||
		    (lead == 0xed && *data > 0x9f) || (lead == 0xf0 && *data < 0x90) ||
		    (lead == 0xf4 && *data > 0x8f))
			return false;
		size -= tails;
		while (tails--)
			if ((*data++ & 0xc0) != 0x80)
				return false;
	}
	return true;
}

static bool sPublishClipboard(uSynergyContext *context, unsigned char id)
{
	struct uSynergyClipboardReceive *rx = &context->m_clipReceive[id];
	struct sspBuf clipboard = { .data = rx->data, .len = rx->size };
	uint32_t count;
	const unsigned char *text = NULL, *bitmap = NULL;
	uint32_t text_len = 0, bitmap_len = 0, bitmap_format = 0;

	if (!context->m_clipboardCallback || !sspNetU32(&clipboard, &count))
		return false;
	for (; count; --count) {
		uint32_t format, size;
		if (!sspNetU32(&clipboard, &format) || !sspNetU32(&clipboard, &size) ||
		    size > clipboard.len - clipboard.pos)
			return false;
		if (format == USYNERGY_CLIPBOARD_FORMAT_TEXT) {
			text = clipboard.data + clipboard.pos;
			text_len = size;
		} else if (format == USYNERGY_CLIPBOARD_FORMAT_BITMAP ||
			   (format == USYNERGY_CLIPBOARD_FORMAT_BITMAP_LEGACY && !bitmap)) {
			bitmap = clipboard.data + clipboard.pos;
			bitmap_len = size;
			bitmap_format = format;
		}
		clipboard.pos += size;
	}
	if (clipboard.pos != clipboard.len)
		return false;
	if (context->m_clipTextOnly) {
		return text && sValidClipboardText(text, text_len) &&
		       context->m_clipboardCallback(context->m_cookie, id, USYNERGY_CLIPBOARD_FORMAT_TEXT, text, text_len);
	}
	if (bitmap && context->m_clipboardCallback(context->m_cookie, id, bitmap_format, bitmap, bitmap_len))
		return true;
	return text && context->m_clipboardCallback(context->m_cookie, id,
			USYNERGY_CLIPBOARD_FORMAT_TEXT, text, text_len);
}

static void sReceiveClipboard(uSynergyContext *context, struct sspBuf *msg)
{
	unsigned char id, mark;
	uint32_t seq, len;
	if (!(sspUChar(msg, &id) && id < 2 && sspNetU32(msg, &seq) &&
	      sspUChar(msg, &mark) && sspNetU32(msg, &len)))
		return;

	struct uSynergyClipboardReceive *rx = &context->m_clipReceive[id];
	if (context->m_clipDisabled || len != msg->len - msg->pos) {
		rx->active = false;
		return;
	}
	if (mark == SYN_DATA_START) {
		rx->active = false;
		size_t expected = 0;
		for (size_t i = msg->pos; i < msg->len; ++i) {
			unsigned char digit = msg->data[i];
			if (digit < '0' || digit > '9')
				return;
			expected = expected * 10 + (digit - '0');
			if (expected > sClipboardWireLimit(context)) {
				logWarn("Ignoring clipboard transfer above the configured limit");
				return;
			}
		}
		if (expected < 4 || !context->m_clipboardCallback)
			return;
		if (expected > rx->capacity) {
			unsigned char *data = realloc(rx->data, expected);
			if (!data)
				return;
			rx->data = data;
			rx->capacity = expected;
		}
		rx->expected = expected;
		rx->size = 0;
		rx->sequence = seq;
		rx->active = true;
		return;
	}
	if (!rx->active || seq != rx->sequence)
		return;
	if (mark == SYN_DATA_CHUNK && len <= rx->expected - rx->size) {
		memcpy(rx->data + rx->size, msg->data + msg->pos, len);
		rx->size += len;
		return;
	}

	rx->active = false;
	if (mark != SYN_DATA_END || len || rx->size != rx->expected ||
	    rx->size > sClipboardWireLimit(context) || !sPublishClipboard(context, id))
		return;

	unsigned char *old_data = context->m_clipBuf[id];
	size_t old_capacity = context->m_clipLen[id];
	context->m_clipBuf[id] = rx->data;
	context->m_clipLen[id] = rx->capacity;
	context->m_clipPos[id] = rx->size;
	rx->data = old_data;
	rx->capacity = old_capacity;
	context->m_clipGrabbed[id] = false;
	context->m_clipGrabPending[id] = false;
}

/**
@brief Parse a single client message, update state, send callbacks and send replies
**/
static void sProcessMessage(uSynergyContext *context, struct sspBuf *msg, bool superseded_motion)
{
	// We have a packet!
	const char *imp;
	char pkt_id[5] = {0};
	if ((imp = sIsWelcome(msg)))
	{
		// Welcome message
		//		kMsgHello			= "Synergy%2i%2i"
		//		kMsgHelloBack		= "Synergy%2i%2i%s"
		uint16_t server_major, server_minor;
		if (!(sspNetU16(msg, &server_major) && sspNetU16(msg, &server_minor))) {
			PARSE_ERROR();
		}
		/* Older wire formats are not implemented by the packet parsers. */
		if (server_major != USYNERGY_PROTOCOL_MAJOR || server_minor < 6) {
			logErr("Unsupported server protocol %u.%u (requires 1.6 or newer 1.x)",
					(unsigned)server_major, (unsigned)server_minor);
			uSynergyDisconnect(context, USYNERGY_ERROR_EBAD);
			return;
		}
		/* Never advertise a minor version newer than the server supports. */
		context->m_protocolMinor = USYNERGY_PROTOCOL_MINOR;
		if (server_minor < context->m_protocolMinor)
			context->m_protocolMinor = server_minor;
		logInfo("Server is %s %" PRIu16 ".%" PRIu16 ", answering as %d.%" PRIu16,
				imp, server_major, server_minor,
				USYNERGY_PROTOCOL_MAJOR, context->m_protocolMinor);

		// Initialize position in reply buffer -- discards leftovers from
		// failed send attempts, ensures no protocol errors on initialization
		context->m_replyCur = context->m_replyBuffer+4;

		if(!(sAddString(context, imp) &&
		      sAddUInt16(context, USYNERGY_PROTOCOL_MAJOR) &&
		      sAddUInt16(context, context->m_protocolMinor) &&
		      sAddUInt32(context, (uint32_t)strlen(context->m_clientName)) &&
		      sAddString(context, context->m_clientName))) {
			REPLY_ERROR();
		}
		if (!sSendReply(context))
		{
			// Send reply failed, let's try to reconnect
			logErr("SendReply failed, trying to reconnect in a second");
			uSynergyDisconnect(context, USYNERGY_ERROR_TIMEOUT);
			context->m_sleepFunc(context->m_cookie, 1000);
		}
		else
		{
			// Let's assume we're connected
			logInfo("Connected as client \"%s\"", context->m_clientName);
			context->m_hasReceivedHello = true;
			context->m_implementation = imp;
		}
		return;
	}
	if (!sspMemMove(pkt_id, msg, 4)) {
		PARSE_ERROR();
	}
	else if (!strcmp(pkt_id, "QINF"))
	{
		// Screen info. Reply with DINF
		//		kMsgQInfo			= "QINF"
		//		kMsgDInfo			= "DINF%2i%2i%2i%2i%2i%2i%2i"
		uint16_t x = 0, y = 0, warp = 0;
		if (!(sAddString(context, "DINF") &&
		      sAddUInt16(context, x) &&
		      sAddUInt16(context, y) &&
		      sAddUInt16(context, context->m_clientWidth) &&
		      sAddUInt16(context, context->m_clientHeight) &&
		      sAddUInt16(context, warp) &&
		      sAddUInt16(context, 0) &&			// mx?
		      sAddUInt16(context, 0))) {		// my?
			REPLY_ERROR();
		}
		sSendReply(context);
		context->m_infoCurrent = false;
		return;
	}
	else if (!strcmp(pkt_id, "CIAK"))
	{
		//		kMsgCInfoAck		= "CIAK"
		context->m_infoCurrent = true;
		return;
	}
	else if (!strcmp(pkt_id, "CROP"))
	{
		context->m_clipLimit = USYNERGY_CLIPBOARD_MAX_SIZE;
		context->m_clipDisabled = false;
		return;
	}
	else if (!strcmp(pkt_id, "CINN"))
	{
		// Screen enter. Reply with CNOP
		//		kMsgCEnter 			= "CINN%2i%2i%4i%2i"
		// Obtain the Synergy sequence number
		if (!(sspNet16(msg, NULL) &&
		      sspNet16(msg, NULL) &&
		      sspNetU32(msg, &context->m_sequenceNumber))) {
			PARSE_ERROR();
		}
		context->m_isCaptured = true;

		/* announce any clipboard grab that was deferred for lack of a
		 * sequence number */
		for (int id = 0; id < 2; ++id) {
			if (context->m_clipGrabPending[id] && !context->m_clipTextOnly) {
				context->m_clipGrabPending[id] = false;
				if (context->m_clipDisabled || context->m_clipPos[id] > context->m_clipLimit) {
					context->m_clipGrabbed[id] = false;
					continue;
				}
				if (!(sAddString(context, "CCLP") &&
				      sAddUInt8(context, id) &&
				      sAddUInt32(context, context->m_sequenceNumber))) {
					PARSE_ERROR();
				}
				sSendReply(context);
			}
		}

		// Call callback
		if (context->m_screenActiveCallback != 0L)
			context->m_screenActiveCallback(context->m_cookie, true);
	}
	else if (!strcmp(pkt_id, "COUT"))
	{
		// Screen leave
		//		kMsgCLeave 			= "COUT"
		context->m_isCaptured = false;

		// Send clipboard data
		for (int id = 0; id < 2; ++id) {
			if (context->m_clipGrabbed[id] && (!context->m_clipGrabPending[id] || context->m_clipTextOnly)) {
				if (!context->m_clipDisabled && (!context->m_clipTextOnly || context->m_sequenceNumber) &&
				    context->m_clipPos[id] <= sClipboardWireLimit(context) &&
				    ((context->m_clipGrabPending[id] && !sSendClipboardGrab(context, id)) ||
				     !sSendClipboard(context, id, context->m_clipPos[id], context->m_clipBuf[id]))) {
					uSynergyDisconnect(context, USYNERGY_ERROR_TIMEOUT);
					return;
				}
				context->m_clipGrabbed[id] = false;
				context->m_clipGrabPending[id] = false;
			}
		}

		// Call callback
		if (context->m_screenActiveCallback != 0L)
			context->m_screenActiveCallback(context->m_cookie, false);
	}
	else if (!strcmp(pkt_id, "CSEC"))
	{
		//Screensaver state
		char active;
		if (!sspChar(msg, &active)) {
			PARSE_ERROR();
		}
		sSendScreensaverCallback(context, active);
	}
	else if (!strcmp(pkt_id, "DMDN"))
	{
		// Mouse down
		//		kMsgDMouseDown		= "DMDN%1i"
		char btn;
		if (!sspChar(msg, &btn)) {
			PARSE_ERROR();
		}
		//logDbgSyn("DMDN: btn %hhd", btn);
		sSendMouseButtonDownCallback(context, btn);
	}
	else if (!strcmp(pkt_id, "DMUP"))
	{
		// Mouse up
		//		kMsgDMouseUp		= "DMUP%1i"
		char btn;
		if (!sspChar(msg, &btn)) {
			PARSE_ERROR();
		}
		//logDbgSyn("DMUP: btn %hhd", btn);
		sSendMouseButtonUpCallback(context, btn);
	}
	else if (!strcmp(pkt_id, "DMMV"))
	{
		// Mouse move. Reply with CNOP
		//		kMsgDMouseMove		= "DMMV%2i%2i"
		int16_t x, y;
		if (!(sspNet16(msg, &x) && sspNet16(msg, &y))) {
			PARSE_ERROR();
		}
		//logDbgSyn("DKMV: x %" PRId16 ", y %" PRId16, x, y);
		if (!superseded_motion)
			sSendMouseMoveCallback(context, false, x, y);
	}
	else if (!strcmp(pkt_id, "DMRM"))
	{
		//Relative mouse move.
		int16_t x, y;
		if (!(sspNet16(msg, &x) && sspNet16(msg, &y))) {
			PARSE_ERROR();
		}
		//logDbgSyn("DKRM: x %" PRId16 ", y %" PRId16, x, y);
		sSendMouseMoveCallback(context, true, x, y);
	}
	else if (!strcmp(pkt_id, "DMWM"))
	{
		// Mouse wheel
		//		kMsgDMouseWheel		= "DMWM%2i%2i"
		//		kMsgDMouseWheel1_0	= "DMWM%2i"
		int16_t x, y;
		if (!(sspNet16(msg, &x) && sspNet16(msg, &y))) {
			PARSE_ERROR();
		}
		//logDbgSyn("DKWM: x %" PRId16 ", y %" PRId16, x, y);
		sSendMouseWheelCallback(context, x, y);
	}
	else if (!strcmp(pkt_id, "DKDN"))
	{
		// Key down
		//		kMsgDKeyDown		= "DKDN%2i%2i%2i"
		//		kMsgDKeyDown1_0		= "DKDN%2i%2i"
		uint16_t id, mod, key;
		if (!(sspNetU16(msg, &id) && sspNetU16(msg, &mod) && sspNetU16(msg, &key))) {
			PARSE_ERROR();
		}
		logDbgSyn("DKDN: id %" PRIu16 ", mod %" PRIx16 ", key %" PRIu16, id, mod, key);
		sSendKeyboardCallback(context, context->m_useRawKeyCodes ? key : id, id, mod, true, false);
	}
	else if (!strcmp(pkt_id, "DKRP"))
	{
		// Key repeat
		//		kMsgDKeyRepeat		= "DKRP%2i%2i%2i%2i"      (1.1+)
		//		kMsgDKeyRepeatLang	= "DKRP%2i%2i%2i%2i%s"   (1.8+, with language)
		//		kMsgDKeyRepeat1_0	= "DKRP%2i%2i%2i"
		uint16_t id, mod, count, key;
		if (!(sspNetU16(msg, &id) &&
		      sspNetU16(msg, &mod) &&
		      sspNetU16(msg, &count) &&
		      sspNetU16(msg, &key))) {
			PARSE_ERROR();
		}
		// Optional trailing language string in 1.8+
		if (msg->pos < msg->len) {
			uint32_t lang_len;
			size_t saved = msg->pos;
			if (sspNetU32(msg, &lang_len) && msg->pos + lang_len <= msg->len) {
				if (!sspSeek(msg, lang_len)) {
					PARSE_ERROR();
				}
			} else {
				msg->pos = saved;
			}
		}
		logDbgSyn("DKRP: id %" PRIu16 ", mod %" PRIx16 ", count %" PRIu16 ", key %" PRIu16, id, mod, count, key);
		sSendKeyboardCallback(context, context->m_useRawKeyCodes ? key : id, id, mod, true, true);
	}
	else if (!strcmp(pkt_id, "DKDL"))
	{
		// Key down with language (v1.8+)
		//   kMsgDKeyDownLang = "DKDL%2i%2i%2i%s"  (id, mod, key, lang)
		uint16_t id, mod, key;
		uint32_t lang_len;
		if (!(sspNetU16(msg, &id) && sspNetU16(msg, &mod) && sspNetU16(msg, &key) && sspNetU32(msg, &lang_len))) {
			PARSE_ERROR();
		}
		if (!sspSeek(msg, lang_len)) {
			PARSE_ERROR();
		}
		logDbgSyn("DKDL: id %" PRIu16 ", mod %" PRIx16 ", key %" PRIu16 " lang_len %" PRIu32, id, mod, key, lang_len);
		sSendKeyboardCallback(context, context->m_useRawKeyCodes ? key : id, id, mod, true, false);
	}
	else if (!strcmp(pkt_id, "SECN") || !strcmp(pkt_id, "LSYN"))
	{
		// Secure input notification / Language synchronisation (v1.7+)
		//   kMsgDSecureInputNotification = "SECN%s"
		//   kMsgDLanguageSynchronisation = "LSYN%s"
		uint32_t slen;
		if (!sspNetU32(msg, &slen)) {
			PARSE_ERROR();
		}
		if (!sspSeek(msg, slen)) {
			PARSE_ERROR();
		}
		if (!strcmp(pkt_id, "SECN"))
			logInfo("Application on the server is blocking the keyboard: %.*s",
					(int)slen, (char *)msg->data + msg->pos - slen);
		else
			logInfo("Server keyboard layouts: %.*s",
					(int)slen, (char *)msg->data + msg->pos - slen);
	}
	else if (!strcmp(pkt_id, "DKUP"))
	{
		// Key up
		//		kMsgDKeyUp			= "DKUP%2i%2i%2i"
		//		kMsgDKeyUp1_0		= "DKUP%2i%2i"
		uint16_t id, mod, key;
		if (!(sspNetU16(msg, &id) && sspNetU16(msg, &mod) && sspNetU16(msg, &key))) {
			PARSE_ERROR();
		}
		logDbgSyn("DKUP: id %" PRIu16 ", mod %" PRIx16 ", key %" PRIu16, id, mod, key);
		sSendKeyboardCallback(context, context->m_useRawKeyCodes ? key : id, id, mod, false, false);
	}
	else if (!strcmp(pkt_id, "DGBT"))
	{
		// Joystick buttons
		//		kMsgDGameButtons	= "DGBT%1i%2i";
		uint8_t	joy_num;
		uint16_t state;
		if (!(sspUChar(msg, &joy_num) && sspNetU16(msg, &state))) {
			PARSE_ERROR();
		}
		if (joy_num<USYNERGY_NUM_JOYSTICKS)
		{
			context->m_joystickButtons[joy_num] = state;
			sSendJoystickCallback(context, joy_num);
		}
	}
	else if (!strcmp(pkt_id, "DGST"))
	{
		// Joystick sticks
		//		kMsgDGameSticks		= "DGST%1i%1i%1i%1i%1i";
		uint8_t	joy_num;
		int8_t state[4];
		if (!(sspUChar(msg, &joy_num) && sspMemMove(state, msg, sizeof(state)))) {
			PARSE_ERROR();
		}
		if (joy_num<USYNERGY_NUM_JOYSTICKS)
		{
			// Copy stick state, then send callback
			memcpy(context->m_joystickSticks[joy_num], state, sizeof(state));
			sSendJoystickCallback(context, joy_num);
		}
	}
	else if (!strcmp(pkt_id, "DSOP"))
	{
		sReadClipboardOptions(context, msg);
	}
	else if (!strcmp(pkt_id, "CALV"))
	{
		// Keepalive, reply with CALV and then CNOP
		//		kMsgCKeepAlive		= "CALV"
		logDbg("Got CALV");
		if (!sAddString(context, "CALV")) {
			REPLY_ERROR();
		}
		sSendReply(context);
		// now reply with CNOP
	}
	else if (!strcmp(pkt_id, "CCLP"))
	{
		// Clipboard grab
		// CCLP%1i%4i
		//
		// 1 uint32: size
		// 4 char: identifier ("CCLP")
		// 1 uint8_t: clipboard ID
		// 1 uint32_t: sequence number
		unsigned char id;
		uint32_t seq;
		if (!(sspUChar(msg, &id) && id < 2 && sspNetU32(msg, &seq))) {
			PARSE_ERROR();
		}
		/* XXX: I think the sequence number is always zero on receive?*/
		context->m_clipGrabbed[id] = false;
		context->m_clipGrabPending[id] = false;
	}
	else if (!strcmp(pkt_id, "DCLP"))
	{
		sReceiveClipboard(context, msg);
	}
	else if (!strcmp(pkt_id, "DFTR") || !strcmp(pkt_id, "DDRG"))
	{
		// File transfer / drag info (v1.5+): "DFTR%1i%s" / "DDRG%2i%s"
		// Not supported by waynergy; consume the payload so the stream
		// stays in sync and ignore.
		uint32_t slen;
		size_t saved = msg->pos;
		if (sspNetU32(msg, &slen) && msg->pos + slen <= msg->len) {
			if (!sspSeek(msg, slen)) {
				PARSE_ERROR();
			}
		} else {
			msg->pos = saved;
			uint8_t mark;
			if (!sspUChar(msg, &mark) || !sspNetU32(msg, &slen) || !sspSeek(msg, slen)) {
				PARSE_ERROR();
			}
		}
		logDbg("Ignoring file-transfer %s", pkt_id);
	}
	else if (!strcmp(pkt_id, "CBYE")) {
		logInfo("Server disconnected");
		uSynergyDisconnect(context, USYNERGY_ERROR_NONE);
		return;
	}
	else if (!strcmp(pkt_id, "EICV")) {
		uint16_t major, minor;
		if (!(sspNetU16(msg, &major) && sspNetU16(msg, &minor))) {
			PARSE_ERROR();
		}
		logErr("Incompatible protocol version %u.%u", (unsigned)major, (unsigned)minor);
		uSynergyDisconnect(context, USYNERGY_ERROR_EBAD);
		return;
	}
	else if (!strcmp(pkt_id, "EUNK")) {
		logErr("Unknown client name (server has no such screen)");
		uSynergyDisconnect(context, USYNERGY_ERROR_EBAD);
		return;
	}
	else if (!strcmp(pkt_id, "EBAD")) {
		logErr("Protocol error");
		uSynergyDisconnect(context, USYNERGY_ERROR_EBAD);
		return;
	}
	else if (!strcmp(pkt_id, "EBSY")) {
		logErr("Other screen already connected with our name");
		uSynergyDisconnect(context, USYNERGY_ERROR_EBSY);
		return;
	}
	else
	{
		// Unknown packet, could be any of these
		//		kMsgCNoop 			= "CNOP"
		//		kMsgCClose 			= "CBYE"
		//		kMsgCClipboard 		= "CCLP%1i%4i"
		//		kMsgCScreenSaver 	= "CSEC%1i"
		//		kMsgDKeyRepeat		= "DKRP%2i%2i%2i%2i"
		//		kMsgDKeyRepeat1_0	= "DKRP%2i%2i%2i"
		//		kMsgDMouseRelMove	= "DMRM%2i%2i"
		//		kMsgEIncompatible	= "EICV%2i%2i"
		//		kMsgEBusy 			= "EBSY"
		//		kMsgEUnknown		= "EUNK"
		//		kMsgEBad			= "EBAD"
		logWarn("Unknown packet '%s'", pkt_id);
		return;
	}
	// Reply with CNOP maybe?
	if(!sAddString(context, "CNOP")) {
		REPLY_ERROR();
	}
	sSendReply(context);
}
#undef USYNERGY_IS_PACKET






/**
@brief Update a connected context
**/
static void sUpdateContext(uSynergyContext *context)
{
	/* Receive data (blocking) */
	int receive_size = USYNERGY_RECEIVE_BUFFER_SIZE - context->m_receiveOfs;
	int num_received = 0;
	uint32_t packlen = 0;
	if (context->m_receiveFunc(context->m_cookie, context->m_receiveBuffer + context->m_receiveOfs, receive_size, &num_received) == false)
	{
		/* Receive failed, let's try to reconnect */
		logErr("Receive failed (%d bytes asked, %d bytes received), trying to reconnect in a second", receive_size, num_received);
		/* The *only* way this can occur normally is with a timeout so that's what we assume*/
		uSynergyDisconnect(context, USYNERGY_ERROR_TIMEOUT);
		context->m_sleepFunc(context->m_cookie, 1000);
		return;
	}
	context->m_receiveOfs += num_received;

	/*	If we didn't receive any data then we're probably still polling to get connected and
		therefore not getting any data back. To avoid overloading the system with a Synergy
		thread that would hammer on polling, we let it rest for a bit if there's no data. */
	if (num_received == 0)
		context->m_sleepFunc(context->m_cookie, 500);

	/* Check for timeouts */
	if (context->m_hasReceivedHello)
	{
		uint32_t cur_time = context->m_getTimeFunc();
		if (num_received == 0)
		{
			/* Timeout after 2 secs of inactivity (we received no CALV) */
			if ((int32_t)(cur_time - context->m_lastMessageTime) > USYNERGY_IDLE_TIMEOUT) {
				uSynergyDisconnect(context, USYNERGY_ERROR_TIMEOUT);
				return;
			}
		}
		else
			context->m_lastMessageTime = cur_time;
	}

	/* Process complete frames in order, then keep only the incomplete tail. */
	size_t received = context->m_receiveOfs;
	size_t consumed = 0;
	while (received - consumed >= 4) {
		uint8_t *frame = context->m_receiveBuffer + consumed;
		packlen = sNetToNative32(frame);
		if (packlen > received - consumed - 4)
			break;

		struct sspBuf msg = {.data = frame + 4, .pos = 0, .len = packlen};
		consumed += packlen + 4;

		/* An immediately following complete absolute move supersedes this
		 * coordinate. Keep processing every frame so replies stay ordered. */
		bool superseded_motion = false;
		if (packlen >= 8 && received - consumed >= 12 &&
		    !memcmp(msg.data, "DMMV", 4)) {
			const uint8_t *next = context->m_receiveBuffer + consumed;
			uint32_t next_len = sNetToNative32(next);
			superseded_motion = next_len >= 8 && next_len <= received - consumed - 4 &&
				!memcmp(next + 4, "DMMV", 4);
		}
		sProcessMessage(context, &msg, superseded_motion);
		if (!context->m_connected)
			return;
	}
	if (consumed) {
		context->m_receiveOfs = received - consumed;
		memmove(context->m_receiveBuffer, context->m_receiveBuffer + consumed, context->m_receiveOfs);
	}

	if (context->m_receiveOfs >= 4 && packlen > USYNERGY_RECEIVE_BUFFER_SIZE - 4) {
		logWarn("Oversized packet (length %" PRIu32 ")", packlen);
		uint32_t remaining = packlen - (context->m_receiveOfs - 4);
		while (remaining) {
			int to_receive = remaining < USYNERGY_RECEIVE_BUFFER_SIZE ? remaining : USYNERGY_RECEIVE_BUFFER_SIZE;
			int discarded = 0;
			if (!context->m_receiveFunc(context->m_cookie, context->m_receiveBuffer, to_receive, &discarded) || discarded <= 0) {
				logErr("Receive failed, trying to reconnect in a second");
				uSynergyDisconnect(context, USYNERGY_ERROR_TIMEOUT);
				context->m_sleepFunc(context->m_cookie, 1000);
				return;
			}
			remaining -= discarded;
		}
		context->m_receiveOfs = 0;
	}
}


//---------------------------------------------------------------------------------------------------------------------
//	Public interface
//---------------------------------------------------------------------------------------------------------------------



/**
@brief Initialize uSynergy context
**/
void uSynergyInit(uSynergyContext *context)
{
	/* Zero memory */
	memset(context, 0, sizeof(uSynergyContext));

	/* Initialize to default state */
	uSynergyDisconnect(context, USYNERGY_ERROR__INIT);
}


/**
@brief Update uSynergy
**/
void uSynergyUpdate(uSynergyContext *context)
{
	if (context->m_connected)
	{
		/* Update context, receive data, call callbacks */
		sUpdateContext(context);
	}
	else
	{
		/* Try to connect */
		if (context->m_lastError >= USYNERGY_ERROR_NONE) {
			if (context->m_errorIsFatal[context->m_lastError]) {
				logErr("Last error received (code %d) is configured as fatal, exiting", context->m_lastError);
				Exit(SES_ERROR_SYN);
			}
		}
		if (context->m_connectFunc(context->m_cookie)) {
			context->m_connected = true;
		} else {
			logErr("Connection attempt failed, trying to reconnect in a second");
			context->m_sleepFunc(context->m_cookie, 1000);
		}
	}
}




/* check all formats in the clipboard message buffer */
static bool uSynergyClipBufContains(uSynergyContext *context, enum uSynergyClipboardId id,
		uint32_t wanted_format, uint32_t len, const void *data)
{
	uint32_t formats, format, flen;
	struct sspBuf buf = {
		.data = context->m_clipBuf[id],
		.pos = 0,
		.len = context->m_clipPos[id]
	};
	if (!buf.data || !buf.len)
		return false;
	if (!sspNetU32(&buf, &formats)) {
		logErr("Clipboard parse error: %d, %d", buf.pos, buf.len);
		return false;
	}
	for (uint32_t i = 0; i < formats; ++i) {
		size_t payload;
		if (!(sspNetU32(&buf, &format) && sspNetU32(&buf, &flen)))
			return false;
		payload = buf.pos;
		if (!sspSeek(&buf, flen))
			return false;
		if (format == wanted_format && flen == len &&
		    !memcmp(data, buf.data + payload, len))
			return true;
	}
	return false;
}

/* generic functions to add values to raw buffer */
static uint8_t *buf_add_int32(uint8_t *buf, uint32_t val)
{
	buf[0] = (val >> 24) & 0xFF;
	buf[1] = (val >> 16) & 0xFF;
	buf[2] = (val >> 8) & 0xFF;
	buf[3] = val & 0xFF;
	return buf + 4;
}
/* Update clipboard buffer from local clipboard */
void uSynergyUpdateClipBuf(uSynergyContext *context, enum uSynergyClipboardId id, uint32_t len, const char *data)
{
	uSynergyUpdateClipData(context, id, USYNERGY_CLIPBOARD_FORMAT_TEXT, len, data);
}

void uSynergyDiscardLocalClipboard(uSynergyContext *context, enum uSynergyClipboardId id)
{
	/* Keep the last received value for watcher-echo detection. */
	if (context->m_clipGrabbed[id])
		context->m_clipPos[id] = 0;
	context->m_clipGrabbed[id] = false;
	context->m_clipGrabPending[id] = false;
}

void uSynergyUpdateClipData(uSynergyContext *context, enum uSynergyClipboardId id,
		uint32_t format, uint32_t len, const void *data)
{
	const bool exceeds_limit = (uint64_t)len + USYNERGY_CLIPBOARD_FORMAT_HEADER_SIZE > sClipboardWireLimit(context);
	if (context->m_clipTextOnly && (context->m_clipDisabled || exceeds_limit ||
	    format != USYNERGY_CLIPBOARD_FORMAT_TEXT || !sValidClipboardText(data, len))) {
		uSynergyDiscardLocalClipboard(context, id);
		return;
	}
	if (context->m_clipDisabled || exceeds_limit || uSynergyClipBufContains(context, id, format, len, data))
		return;

	context->m_clipGrabbed[id] = true;
	context->m_clipPos[id] = len + USYNERGY_CLIPBOARD_FORMAT_HEADER_SIZE;
	if (context->m_clipLen[id] < context->m_clipPos[id]) {
		context->m_clipLen[id] = context->m_clipPos[id];
		context->m_clipBuf[id] = xrealloc(context->m_clipBuf[id], context->m_clipLen[id]);
	}
	/*populate buffer*/
	uint8_t *buf = context->m_clipBuf[id];
	buf = buf_add_int32(buf, 1); //formats
	buf = buf_add_int32(buf, format);
	buf = buf_add_int32(buf, len); //length of actual data
	memmove(buf, data, len);
	/* Synergy 3 servers reply EBAD to a grab sent before the first screen
	 * enter (sequence number still 0), so defer it until CINN arrives */
	if (context->m_clipTextOnly || !context->m_hasReceivedHello || !context->m_sequenceNumber) {
		context->m_clipGrabPending[id] = true;
		return;
	}
	/* send CCLP  -- CCLP%1i%4i */
	if (!(sAddString(context, "CCLP") &&
	      sAddUInt8(context, id) &&
	      sAddUInt32(context, context->m_sequenceNumber))) {
		REPLY_ERROR();
	}
	sSendReply(context);
}

/* Update resolution */
void uSynergyUpdateRes(uSynergyContext *context, int16_t width, int16_t height)
{
	/* Keep the last valid geometry while outputs disappear or reconfigure. */
	if (width <= 0 || height <= 0) {
		logWarn("Ignoring screen geometry %dx%d, keeping %" PRIu16 "x%" PRIu16,
				width, height, context->m_clientWidth, context->m_clientHeight);
		return;
	}
	if (width == context->m_clientWidth && height == context->m_clientHeight)
		return;
	context->m_clientWidth = width;
	context->m_clientHeight = height;
	if (context->m_connected && context->m_hasReceivedHello) {
		logDbg("Sending DINF to update screen resolution");
		/* send information update */
		uint16_t x = 0, y = 0, warp = 0;
		sAddString(context, "DINF");
		sAddUInt16(context, x);
		sAddUInt16(context, y);
		sAddUInt16(context, context->m_clientWidth);
		sAddUInt16(context, context->m_clientHeight);
		sAddUInt16(context, warp);
		sAddUInt16(context, 0);         // mx?
		sAddUInt16(context, 0);         // my?
		sSendReply(context);
		context->m_infoCurrent = false;
	}
}

