# Validation record tests

`test_validity.cc` checks the loader (`src/common/validity.cpp`) against fixed records in a temporary folder: a record
that is read is listed with its checks, one without a record is named, values inside every range give no warning,
values outside give one warning each with their place, the report comes once, `validity_report: off` prints nothing,
and a record naming an unknown key, an unknown field, a wrong result word or the wrong place stops the run (rc 2).

```
Y=<yaml-cpp include dir>; L=<libyaml-cpp.a>
g++ -std=c++17 -I ../../include -I $Y -o test_validity test_validity.cc ../../src/common/validity.cpp $L && ./test_validity
```
