/* SPDX-License-Identifier: Apache-2.0 */
/* Called by PL/Python with its interpreter initialized and the GIL held. */
#include <Python.h>
#include "postgres.h"
#include "catalog/pg_type_d.h"
#include "varatt.h"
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

/* Keep the Python dictionary in the executor's invocation/partition context.
 * A backend error or a LIMIT can end either before the next worker call. */
static void
release_dict(void *opaque)
{
	PythonState *state = opaque;
	PyGILState_STATE gil = PyGILState_Ensure();

	Py_DECREF((PyObject *) state->dict);
	state->dict = NULL;
	PyGILState_Release(gil);
}

static PyObject *
state_dict(PythonState *state)
{
	if (!state->dict)
	{
		state->dict = PyDict_New();
		if (!state->dict)
			return NULL;
		state->cleanup.func = release_dict;
		state->cleanup.arg = state;
		MemoryContextRegisterResetCallback(state->owner, &state->cleanup);
	}
	Py_INCREF((PyObject *) state->dict);
	return (PyObject *) state->dict;
}

/* Read one field per NullableDatum without packing states or NULL flags.
 * Slicing a typed memoryview changes its stride and keeps the underlying
 * memory borrowed. The other field and the padding are outside the slice. */
static PyObject *
state_field(const char *field, int nrows, int width, const char *fmt, bool writable)
{
	Size stride = sizeof(NullableDatum);
	Size bytes = nrows ? (Size) (nrows - 1) * stride + width : 0;
	PyObject *raw = view(field, bytes, fmt, writable);
	PyObject *step = PyLong_FromSize_t(stride / width);
	PyObject *slice = step ? PySlice_New(NULL, NULL, step) : NULL;
	PyObject *result = raw && slice ? PyObject_GetItem(raw, slice) : NULL;

	Py_XDECREF(slice);
	Py_XDECREF(step);
	Py_XDECREF(raw);
	return result;
}

static PyObject *
state_values(const BorrowedCall *call)
{
	const VexecFinalBatch *f = call->final;
	const char *values = (const char *) &f->states[0].value;
	int width;

	if (call->varlena_states)
	{
		PyObject *items = PyTuple_New(f->nrows);

		if (!items)
			return NULL;
		for (int i = 0; i < f->nrows; i++)
		{
			const struct varlena *v = call->varlena_states[i];
			PyObject *item;

			if (v)
				item = view(VARDATA_ANY(v), VARSIZE_ANY_EXHDR(v), "B", false);
			else
			{
				Py_INCREF(Py_None);
				item = Py_None;
			}
			if (!item)
			{
				Py_DECREF(items);
				return NULL;
			}
			PyTuple_SET_ITEM(items, i, item);
		}
		return items;
	}
	width = vexec_python_width(f->state_type);
#ifdef WORDS_BIGENDIAN
	values += sizeof(Datum) - width;
#endif
	return state_field(values, f->nrows, width, format(f->state_type), call->groups != NULL);
}

static PyObject *
state_column(const BorrowedCall *call)
{
	const VexecFinalBatch *f = call->final;
	PyObject *dict = PyDict_New();

	if (dict && (!put(dict, "values", state_values(call)) ||
				 !put(dict, "nulls", state_field((const char *) &f->states[0].isnull,
												 f->nrows, sizeof(bool), "?", call->groups != NULL))))
		Py_CLEAR(dict);
	return dict;
}

static PyObject *
output_column(const VexecVectorOutput *out, int capacity)
{
	return column(out->type, capacity, out->width, out->stride, out->values, out->validity, NULL, 0, true);
}

static PyObject *
output_columns(const BorrowedCall *call)
{
	PyObject *cols = PyTuple_New(call->noutputs);

	if (cols)
		for (int i = 0; i < call->noutputs; i++)
		{
			PyObject *col = output_column(&call->outputs[i], call->capacity);

			if (!col)
			{
				Py_DECREF(cols);
				return NULL;
			}
			PyTuple_SET_ITEM(cols, i, col);
		}
	return cols;
}

/* The read-only frame view has eight native ints per output. */
StaticAssertDecl(sizeof(VexecWindowFrame) == 8*sizeof(int) &&
				 offsetof(VexecWindowFrame, spans) == 2*sizeof(int) &&
				 offsetof(VexecWindowSpan, end) == sizeof(int), "window frame buffer layout");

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
		(out ? !put(dict, "output", output_column(out, call->capacity)) :
		 PyDict_SetItemString(dict, "output", Py_None) < 0) ||
		(call->outputs && !put(dict, "outputs", output_columns(call))) ||
		(call->final && !put(dict, "states", state_column(call))) ||
		(call->groups && !put(dict, "group_ids", view(call->groups->ids,
													(Size) b->count * sizeof(int), "i", false))) ||
		(call->state && !put(dict, "state", state_dict(call->state))) ||
		(call->frames && (!put(dict, "frames", view(call->frames,
											(Size) call->capacity * sizeof(*call->frames), "i", false)) ||
						   !put(dict, "frame_count", PyLong_FromLong(call->capacity)))) ||
		(call->mode && (!put(dict, "mode", PyUnicode_FromString(call->mode)) ||
						!put(dict, "position", PyLong_FromLongLong(call->position)))) ||
		(call->mode && strcmp(call->mode, "stream") == 0 &&
		 (!put(dict, "preceding", PyLong_FromLong(call->preceding)) ||
		  !put(dict, "exclude_current", PyBool_FromLong(call->exclude_current)))))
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
