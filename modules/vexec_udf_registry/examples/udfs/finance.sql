-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
CREATE OR REPLACE FUNCTION calculate_tax(amount numeric, rate numeric DEFAULT 0.20)
RETURNS numeric LANGUAGE SQL IMMUTABLE STRICT PARALLEL SAFE
RETURN round(amount * rate, 2);

CREATE FUNCTION customer_label(customer text)
RETURNS text LANGUAGE plpgsql IMMUTABLE CALLED ON NULL INPUT PARALLEL SAFE
AS $label$
BEGIN
    IF customer IS NULL THEN
        RETURN 'Guest';
    END IF;
    RETURN 'Customer ' || customer;
END;
$label$;
