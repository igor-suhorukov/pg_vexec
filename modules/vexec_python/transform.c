/* SPDX-License-Identifier: Apache-2.0 */
/* Called by PL/Python with its interpreter initialized and the GIL held. */
#include <Python.h>
#include "postgres.h"
#include "catalog/pg_type_d.h"
#include "varatt.h"
#include "bridge.h"

PG_FUNCTION_INFO_V1(batch_view_to_python);
PG_FUNCTION_INFO_V1(raw_batch_view_to_python);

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
	   const uint64 *validity, bool writable)
{
	Size size = length ? (Size) (length - 1) * stride + width : 0;
	PyObject *dict = PyDict_New();

	if (!dict)
		return NULL;
	if (!put(dict, "values", view(data, size, format(type), writable)) ||
		!put(dict, "stride", PyLong_FromLong(stride / width)) ||
		!put(dict, "validity", view(validity, (Size) ((length + 63) / 64) * sizeof(uint64),
									"Q", writable)))
	{
		Py_DECREF(dict);
		return NULL;
	}
	return dict;
}

/* Return a read-only int view owned by Python. No PostgreSQL allocation
 * or error unwinding is needed when the worker requests it lazily. */
static PyObject *
normalized_slots(const VexecVectorBatch *b, const VexecVectorInput *arg)
{
	PyObject *bytes, *raw, *slots;
	char *dst;

	if (!arg->row_index && arg->column.encoding == VEXEC_FLAT)
		Py_RETURN_NONE;
	bytes = PyBytes_FromStringAndSize(NULL, (Py_ssize_t) b->count * sizeof(int));
	if (!bytes)
		return NULL;
	dst = PyBytes_AS_STRING(bytes);
	for (int i = 0; i < b->count; i++)
	{
		int slot = vexec_vector_slot(arg, vexec_vector_row(b, i));

		memcpy(dst + (Size) i * sizeof(int), &slot, sizeof(int));
	}
	raw = PyMemoryView_FromObject(bytes);
	Py_DECREF(bytes);
	if (!raw)
		return NULL;
	slots = PyObject_CallMethod(raw, "cast", "s", "i");
	Py_DECREF(raw);
	return slots;
}

static PyObject *
resolve_slots(PyObject *self, PyObject *unused)
{
	unsigned long long token;
	int index;
	const BorrowedCall *call;

	if (!PyArg_ParseTuple(self, "Ki", &token, &index))
		return NULL;
	call = vexec_python_active(token);
	if (!call)
		return PyErr_Format(PyExc_RuntimeError, "batch view is outside its originating call");
	return normalized_slots(call->batch, &call->batch->args[index]);
}

static PyMethodDef resolve_method = {"resolve_slots", resolve_slots, METH_NOARGS,
	"Resolve selected logical rows to value slots for this invocation."};

static PyObject *
slot_resolver(const BorrowedCall *call, int index)
{
	PyObject *key = Py_BuildValue("(Ki)", (unsigned long long) call->token, index);
	PyObject *method = key ? PyCFunction_New(&resolve_method, key) : NULL;

	Py_XDECREF(key);
	return method;
}

static PyObject *
input_column(const BorrowedCall *call, int index, bool physical)
{
	const VexecVectorBatch *b = call->batch;
	const VexecVectorInput *arg = &b->args[index];
	const VexecColumn *c = &arg->column;
	const VexecColumn *src = vexec_vector_values(arg);
	int length = c->encoding == VEXEC_CONST ? 1 : arg->length;
	int nvalues = c->encoding == VEXEC_DICT ? c->ndictionary : length;
	PyObject *dict = column(arg->type, nvalues, src->width, src->stride, src->values,
							src->validity, false);

	if (!dict)
		return NULL;
	if (physical)
	{
		const char *encoding = c->encoding == VEXEC_CONST ? "constant" :
							   c->encoding == VEXEC_DICT ? "dictionary" : "flat";

		if (!put(dict, "encoding", PyUnicode_FromString(encoding)) ||
			!put(dict, "row_index", view(arg->row_index, (Size) b->nrows * sizeof(int), "i", false)) ||
			!put(dict, "codes", view(c->codes, (Size) length * sizeof(int32), "i", false)) ||
			!put(dict, "row_validity", view(c->validity, (Size) ((length + 63) / 64) * sizeof(uint64),
										   "Q", false)) ||
			!put(dict, "resolve_slots", slot_resolver(call, index)))
			Py_CLEAR(dict);
	}
	else if (!put(dict, "slots", normalized_slots(b, arg)))
		Py_CLEAR(dict);
	return dict;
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
	PyObject *dict = column(out->type, capacity, out->width, out->stride, out->values, out->validity, true);

	if (dict && PyDict_SetItemString(dict, "slots", Py_None) < 0)
		Py_CLEAR(dict);
	return dict;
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

static Datum
batch_to_python(FunctionCallInfo fcinfo, bool physical)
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
		PyObject *arg = input_column(call, i, physical);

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

Datum
batch_view_to_python(PG_FUNCTION_ARGS)
{
	return batch_to_python(fcinfo, false);
}

Datum
raw_batch_view_to_python(PG_FUNCTION_ARGS)
{
	return batch_to_python(fcinfo, true);
}
