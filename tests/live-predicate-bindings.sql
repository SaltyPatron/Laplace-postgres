-- Read-only publication check. Bind the two surface values with psql
-- -v predicate=... -v argument=... on a database with the frames admitted.
-- Only an argument occupying a declared slot on the same observed predicate
-- can select a frame. Resolve labels after intersecting the evidence.
WITH input AS MATERIALIZED (
 SELECT laplace_text_id(:'predicate') form,laplace_text_id(:'argument') arg,
        ARRAY[laplace_bank_bit('kind','claim')]::smallint[] bits,
        laplace_text_id('predicate') pred,laplace_text_id('surface form') surface
), anchors AS MATERIALIZED (
 SELECT entity,laplace_parts(path) p FROM input CROSS JOIN LATERAL
 laplace_claims_each(ARRAY[form,arg],NULL,bits,'{}',2::smallint,ARRAY[pred,surface],3)
), edges AS MATERIALIZED (
 SELECT entity,laplace_parts(path) p FROM input CROSS JOIN LATERAL
 laplace_claims_each(ARRAY(SELECT p[1] FROM anchors WHERE p[2]=pred AND p[3]=form),NULL,bits,'{}',1::smallint,NULL,3)
), applicable AS MATERIALIZED (
 SELECT DISTINCT e.p[1] occurrence FROM edges e JOIN anchors a ON e.p[3]=a.p[1]
 CROSS JOIN input WHERE a.p[2]=surface AND a.p[3]=arg
), scoped AS MATERIALIZED (
 SELECT e.p[1] occurrence,e.p[2] slot,e.p[3] span,s.p[3] sense
 FROM applicable JOIN edges e ON e.p[1]=occurrence
 JOIN edges s ON s.p[1]=occurrence AND s.p[2]=laplace_text_id('sense')
 WHERE e.p[2]<>s.p[2]
), slots AS MATERIALIZED (
 SELECT laplace_parts(path) p FROM input CROSS JOIN LATERAL
 laplace_claims_each(ARRAY(SELECT DISTINCT sense FROM scoped),NULL,bits,'{}',1::smallint,ARRAY[laplace_text_id('argument slot')],3)
), roles AS MATERIALIZED (
 SELECT * FROM scoped JOIN slots ON p[1]=sense AND p[3]=slot
), grounded AS MATERIALIZED (
 SELECT DISTINCT occurrence,sense FROM roles r JOIN anchors a ON a.p[1]=r.span
 CROSS JOIN input WHERE a.p[2]=surface AND a.p[3]=arg
), words AS MATERIALIZED (
 SELECT laplace_parts(path) p FROM input CROSS JOIN LATERAL
 laplace_claims_each(ARRAY(SELECT DISTINCT span FROM roles),NULL,bits,'{}',1::smallint,ARRAY[surface],3)
), details AS MATERIALIZED (
 SELECT laplace_parts(path) p FROM input CROSS JOIN LATERAL
 laplace_claims_each(ARRAY(SELECT DISTINCT slot FROM roles),NULL,bits,'{}',1::smallint,ARRAY[laplace_text_id('description')],3)
)
SELECT r.occurrence,laplace_text(sense) roleset,laplace_text(d.p[3]) role,laplace_text(w.p[3]) surface
FROM roles r JOIN grounded USING (occurrence,sense) JOIN words w ON r.span=w.p[1] LEFT JOIN details d ON d.p[1]=slot ORDER BY 1,2,3,4;
