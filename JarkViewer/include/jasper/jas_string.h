/*
 * Copyright (c) 1999-2000 Image Power, Inc. and the University of
 *   British Columbia.
 * Copyright (c) 2001-2002 Michael David Adams.
 * All rights reserved.
 */

/* __START_OF_JASPER_LICENSE__
 * 
 * JasPer License Version 2.0
 * 
 * Copyright (c) 2001-2006 Michael David Adams
 * Copyright (c) 1999-2000 Image Power, Inc.
 * Copyright (c) 1999-2000 The University of British Columbia
 * 
 * All rights reserved.
 * 
 * Permission is hereby granted, free of charge, to any person (the
 * "User") obtaining a copy of this software and associated documentation
 * files (the "Software"), to deal in the Software without restriction,
 * including without limitation the rights to use, copy, modify, merge,
 * publish, distribute, and/or sell copies of the Software, and to permit
 * persons to whom the Software is furnished to do so, subject to the
 * following conditions:
 * 
 * 1.  The above copyright notices and this permission notice (which
 * includes the disclaimer below) shall be included in all copies or
 * substantial portions of the Software.
 * 
 * 2.  The name of a copyright holder shall not be used to endorse or
 * promote products derived from the Software without specific prior
 * written permission.
 * 
 * THIS DISCLAIMER OF WARRANTY CONSTITUTES AN ESSENTIAL PART OF THIS
 * LICENSE.  NO USE OF THE SOFTWARE IS AUTHORIZED HEREUNDER EXCEPT UNDER
 * THIS DISCLAIMER.  THE SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS
 * "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING
 * BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A
 * PARTICULAR PURPOSE AND NONINFRINGEMENT OF THIRD PARTY RIGHTS.  IN NO
 * EVENT SHALL THE COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, OR ANY SPECIAL
 * INDIRECT OR CONSEQUENTIAL DAMAGES, OR ANY DAMAGES WHATSOEVER RESULTING
 * FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT,
 * NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION
 * WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.  NO ASSURANCES ARE
 * PROVIDED BY THE COPYRIGHT HOLDERS THAT THE SOFTWARE DOES NOT INFRINGE
 * THE PATENT OR OTHER INTELLECTUAL PROPERTY RIGHTS OF ANY OTHER ENTITY.
 * EACH COPYRIGHT HOLDER DISCLAIMS ANY LIABILITY TO THE USER FOR CLAIMS
 * BROUGHT BY ANY OTHER ENTITY BASED ON INFRINGEMENT OF INTELLECTUAL
 * PROPERTY RIGHTS OR OTHERWISE.  AS A CONDITION TO EXERCISING THE RIGHTS
 * GRANTED HEREUNDER, EACH USER HEREBY ASSUMES SOLE RESPONSIBILITY TO SECURE
 * ANY OTHER INTELLECTUAL PROPERTY RIGHTS NEEDED, IF ANY.  THE SOFTWARE
 * IS NOT FAULT-TOLERANT AND IS NOT INTENDED FOR USE IN MISSION-CRITICAL
 * SYSTEMS, SUCH AS THOSE USED IN THE OPERATION OF NUCLEAR FACILITIES,
 * AIRCRAFT NAVIGATION OR COMMUNICATION SYSTEMS, AIR TRAFFIC CONTROL
 * SYSTEMS, DIRECT LIFE SUPPORT MACHINES, OR WEAPONS SYSTEMS, IN WHICH
 * THE FAILURE OF THE SOFTWARE OR SYSTEM COULD LEAD DIRECTLY TO DEATH,
 * PERSONAL INJURY, OR SEVERE PHYSICAL OR ENVIRONMENTAL DAMAGE ("HIGH
 * RISK ACTIVITIES").  THE COPYRIGHT HOLDERS SPECIFICALLY DISCLAIM ANY
 * EXPRESS OR IMPLIED WARRANTY OF FITNESS FOR HIGH RISK ACTIVITIES.
 * 
 * __END_OF_JASPER_LICENSE__
 */

/*!
 * @file jas_string.h
 * @brief String Library
 */

#ifndef	JAS_STRING_H
#define	JAS_STRING_H

/******************************************************************************\
* Includes.
\******************************************************************************/

/* The configuration header file should be included first. */
#include <jasper/jas_config.h>

#include <jasper/jas_types.h>

#include <stdarg.h>

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * @addtogroup module_string
 * @{
 */

/******************************************************************************\
* Functions.
\******************************************************************************/

/*!
@brief
Create a copy of a null-terminated string.

@details
This function has a behavior similar to the well-known strdup function.
*/
JAS_EXPORT
char *jas_strdup(const char *);

/*!
@brief
Create a string from a printf-style format string and arguments.

@param fmt
The printf-style format string.

@details
This function formats its arguments in the same way as @c printf, and
returns the result as a newly allocated null-terminated string.
The memory for the string is allocated via jas_malloc(), and the caller
is responsible for freeing it via jas_free().

@returns
If successful, a pointer to the newly allocated string is returned.
Otherwise (e.g., due to an encoding error, a formatted string whose length
exceeds INT_MAX, or a failure to allocate memory), a null pointer is
returned.
*/
JAS_EXPORT
JAS_ATTRIBUTE_PRINTF(1, 2)
char *jas_strformat(const char *fmt, ...);

/*!
@brief
Create a string from a printf-style format string and a variable argument
list.

@param fmt
The printf-style format string.
@param ap
The variable argument list.

@details
This function is identical to jas_strformat(), except that the arguments
are passed as a @c va_list (in the same way as for @c vprintf).
Unlike for @c vprintf, the argument list @c ap is not consumed (since this
function only uses copies of it), so it can still be used by the caller
afterwards.

@returns
If successful, a pointer to the newly allocated string is returned.
Otherwise, a null pointer is returned.
*/
JAS_EXPORT
JAS_ATTRIBUTE_PRINTF(1, 0)
char *jas_vstrformat(const char *fmt, va_list ap);

/*!
@brief
Extract tokens from a string.

@details
This function has a similar behavior as @c strtok_r in the POSIX standard.
*/
JAS_EXPORT
char *jas_strtok(char *str, const char *delim, char **saveptr);

/*!
@brief
Split a string into tokens based on specified delimiters.

@param string
A pointer to a null-terminated string to be split into tokens.
@param delim
A pointer to a null-terminated string contained characters used to delimit
tokens.
@param tokens_buf
A pointer to the output token array.
@param max_tokens_buf
A pointer to the allocated size of the token array.
@param num_tokens_buf
A pointer to the number of elements in the token array.

@details
The memory to hold token information is allocated via jas_malloc()
and friends.

@returns
If successful, zero is returned.
Otherwise, a nonzero value is returned.
*/
JAS_EXPORT
int jas_stringtokenize(const char *string, const char *delim,
  char ***tokens_buf, size_t *max_tokens_buf, size_t *num_tokens_buf);

/*!
@brief
Convert a string to an intmax_t value.

@param s
A pointer to the null-terminated string to be converted.
@param value
A pointer to the object in which to store the converted value.

@details
The string must consist entirely of a decimal integer with an optional
sign.
Unlike strtoimax, leading whitespace is not allowed.

@returns
If the string is valid and its value can be represented as an intmax_t,
zero is returned and the value is stored in *value.
Otherwise, -1 is returned and *value is not modified.
*/
JAS_EXPORT
int jas_strtointmax(const char *s, intmax_t *value);

/*!
@brief
Convert a string to a uintmax_t value.

@param s
A pointer to the null-terminated string to be converted.
@param value
A pointer to the object in which to store the converted value.

@details
The string must consist entirely of a decimal integer without a sign.
Unlike strtoumax, leading whitespace and a sign are not allowed.

@returns
If the string is valid and its value can be represented as a uintmax_t,
zero is returned and the value is stored in *value.
Otherwise, -1 is returned and *value is not modified.
*/
JAS_EXPORT
int jas_strtouintmax(const char *s, uintmax_t *value);

/*!
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif
