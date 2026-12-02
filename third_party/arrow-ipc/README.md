These private headers come from Apache Arrow commit
`9b34c4a6a8856212b885f6a1e934795af04f3192`. The four generated IPC headers
are from `cpp/src/generated`. The FlatBuffers 24.3.6 headers are from
`cpp/thirdparty/flatbuffers/include`. The Parquet component uses them to read
and write the optional serialized Arrow schema in a Parquet footer.

Both projects use the Apache License 2.0. See
[the license](../../LICENSE) and
[Arrow's NOTICE](../licenses/arrow-NOTICE.txt).
