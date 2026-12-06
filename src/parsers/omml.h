/* omml.h - Office Math (OMML) to LaTeX (internal) */
#ifndef EXTRACT_PARSERS_OMML_H
#define EXTRACT_PARSERS_OMML_H

#include "xdom.h"
#include "extract/buf.h"

/* Append the LaTeX of the m:oMath element omath to out, as docling's
 * str(oMath2Latex(omath)) gives it (not stripped). ns[k] is the namespace
 * code of element k; m_ns the code of the math namespace. */
void ux_omml_latex(const xdom *x, const unsigned char *ns, int m_ns, int omath, ux_buf *out);

#endif
