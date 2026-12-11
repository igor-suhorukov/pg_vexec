/* SPDX-License-Identifier: Apache-2.0 */
/* Called by PL/Python with its interpreter initialized and the GIL held. */
#include <Python.h>
#include "postgres.h"
#include "catalog/pg_type_d.h"
#include "bridge.h"

PG_FUNCTION_INFO_V1(batch_view_to_python);

static const char *
format(Oid type)
{
	switch (type)
	{
		case INT2OID: return "h";
		case INT4OID: return "i";
		case INT8OID: return "q";
		case FLOAT4OID: return "f";
		case FLOAT8OID: return "d";
		default: elog(ERROR, "unsupported batch_view type %u", type);
	}
	pg_unreachable();
}

/* Consume the new reference on success and failure. */
static bool
put(PyObject *dict, const char *key, PyObject *value)
{
	int status;

	if (!value)
		return false;
	status = PyDict_SetItemString(dict, key, value);
	Py_DECREF(value);
	return status == 0;
}

static PyObject *
view(const void *data, Size bytes, const char *fmt, bool writable)
{
	PyObject *raw, *typed;

	if (!data)
		Py_RETURN_NONE;
	raw = PyMemoryView_FromMemory((char *) data, bytes, writable ? PyBUF_WRITE : PyBUF_READ);
	if (!raw)
		return NULL;
	typed = PyObject_CallMethod(raw, "cast", "s", fmt);
	Py_DECREF(raw);
	return typed;
}

static PyObject *
column(Oid type, int length, int width, int stride, const void *data,
	   const uint64 *validity, const int *slots, int count, bool writable)
{
	Size size = length ? (Size) (length - 1) * stride + width : 0;
	PyObject *dict = PyDict_New();

	if (!dict)
		return NULL;
	if (!put(dict, "values", view(data, size, format(type), writable)) ||
		!put(dict, "stride", PyLong_FromLong(stride / width)) ||
		!put(dict, "validity", view(validity, (Size) ((length + 63) / 64) * sizeof(uint64),
									"Q", writable)) ||
		!put(dict, "slots", view(slots, (Size) count * sizeof(int), "i", false)))
	{
		Py_DECREF(dict);
		return NULL;
	}
	return dict;
}

static PyObject *
input_column(const BorrowedCall *call, const VexecVectorInput *arg)
{
	const VexecVectorBatch *b = call->batch;
	const VexecColumn *src = vexec_vector_values(arg);
	int length = arg->length;
	int *slots = NULL;

	if (arg->row_index || arg->column.encoding != VEXEC_FLAT)
	{
		slots = MemoryContextAlloc(call->memory, sizeof(int) * b->count);
		for (int i = 0; i < b->count; i++)
			slots[i] = vexec_vector_slot(arg, vexec_vector_row(b, i));
	}
	if (arg->column.encoding == VEXEC_CONST)
		length = 1;
	else if (arg->column.encoding == VEXEC_DICT)
		length = arg->column.ndictionary;
	return column(arg->type, length, src->width, src->stride, src->values,
				  src->validity, slots, b->count, false);
}

Datum
batch_view_to_python(PG_FUNCTION_ARGS)
{
	const BorrowedCall *call = vexec_python_current(PG_GETARG_UINT32(0));
	const VexecVectorBatch *b = call->batch;
	VexecVectorOutput *out = call->output;
	PyObject *dict = PyDict_New();
	PyObject *args = PyTuple_New(b->nargs);

	if (!dict || !args)
		goto fail;
	for (int i = 0; i < b->nargs; i++)
	{
		PyObject *arg = input_column(call, &b->args[i]);

		if (!arg)
			goto fail;
		PyTuple_SET_ITEM(args, i, arg);
	}
	if (PyDict_SetItemString(dict, "inputs", args) < 0 ||
		!put(dict, "first", PyLong_FromLong(b->first)) ||
		!put(dict, "count", PyLong_FromLong(b->count)) ||
		!put(dict, "nrows", PyLong_FromLong(b->nrows)) ||
		!put(dict, "rows", view(b->rows, sizeof(int) * b->count, "i", false)) ||
		(out ? !put(dict, "output", column(out->type, b->nrows, out->width, out->stride,
										  out->values, out->validity, NULL, 0, true)) :
		 PyDict_SetItemString(dict, "output", Py_None) < 0))
		goto fail;
	Py_DECREF(args);
	PG_RETURN_POINTER(dict);

fail:
	Py_XDECREF(args);
	Py_XDECREF(dict);
	PyErr_Clear();
	ereport(ERROR, (errmsg("could not create PL/Python batch memory views")));
	PG_RETURN_NULL();
}
