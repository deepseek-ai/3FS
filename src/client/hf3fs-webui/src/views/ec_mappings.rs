use hf3fs_client::RoutingInfo;
use std::collections::HashMap;

use crate::components::{self, LayoutContext};

/// JSON-escape a string for embedding in a JS string literal.
fn js_str(s: &str) -> String {
    s.replace('\\', "\\\\")
        .replace('"', "\\\"")
        .replace('\n', "\\n")
        .replace('\r', "\\r")
        .replace('\t', "\\t")
}

pub fn list_page(
    ctx: &LayoutContext,
    info: &RoutingInfo,
    _params: &HashMap<String, String>,
) -> String {
    // Collect all EC mappings; sort by mapping_id for stable initial order.
    let mut mappings: Vec<(u32, &hf3fs_client::CrEcMappingInfo)> = info
        .cr_ec_mappings
        .iter()
        .map(|(k, v)| (k.parse::<u32>().unwrap_or(0), v))
        .collect();
    mappings.sort_by_key(|(id, _)| *id);

    let mut rows_json = String::from("[");
    for (i, (mapping_id, m)) in mappings.iter().enumerate() {
        let enc_type = components::encoding_type_str(&m.encoding_args.encoding_type);
        let data_k = m.encoding_args.data_fragments;
        let parity_m = m.encoding_args.parity_fragments;
        let cr_ct = m.cr_chain_table_id;
        let cr_ct_ver = m.cr_chain_table_version;
        let ec_ct = m.ec_chain_table_id;
        let ec_ct_ver = m.ec_chain_table_version;
        let group = m.cr_group_size;
        let data_parity = js_str(&format!("{}+{}", data_k, parity_m));
        let space_url = format!("{}/ec-mappings/{}/space", ctx.cluster_prefix, mapping_id);
        let space_link = js_str(&format!(
            r#"<a href="{space_url}" class="id-link">Space</a>"#
        ));

        if i > 0 {
            rows_json.push(',');
        }
        rows_json.push_str(&format!(
            concat!(
                r#"{{"#,
                r#""mapping_id":{mapping_id},"#,
                r#""cr_chain_table_id":{cr_ct},"#,
                r#""cr_chain_table_version":{cr_ct_ver},"#,
                r#""ec_chain_table_id":{ec_ct},"#,
                r#""ec_chain_table_version":{ec_ct_ver},"#,
                r#""cr_group_size":{group},"#,
                r#""encoding_type":"{enc_type}","#,
                r#""data_parity":"{data_parity}","#,
                r#""space_link":"{space_link}""#,
                r#"}}"#
            ),
            mapping_id = mapping_id,
            cr_ct = cr_ct,
            cr_ct_ver = cr_ct_ver,
            ec_ct = ec_ct,
            ec_ct_ver = ec_ct_ver,
            group = group,
            enc_type = enc_type,
            data_parity = data_parity,
            space_link = space_link,
        ));
    }
    rows_json.push(']');

    let columns_json = concat!(
        r#"["#,
        r#"{"key":"mapping_id","label":"Mapping ID","type":"link","entity":"ec-mappings"},"#,
        r#"{"key":"cr_chain_table_id","label":"CR Chain Table","type":"ctlink"},"#,
        r#"{"key":"cr_chain_table_version","label":"CR Version","type":"id"},"#,
        r#"{"key":"ec_chain_table_id","label":"EC Chain Table","type":"ctlink"},"#,
        r#"{"key":"ec_chain_table_version","label":"EC Version","type":"id"},"#,
        r#"{"key":"cr_group_size","label":"CR Group Size","type":"id"},"#,
        r#"{"key":"encoding_type","label":"Encoding Type","type":"enum","values":["JERASURE_RS_CAUCHY","JERASURE_RS_VAND","ISA_L_RS_CAUCHY","ISA_L_RS_VAND","LIBERASURECODE_RS_VAND"]},"#,
        r#"{"key":"data_parity","label":"Data + Parity","type":"text"},"#,
        r#"{"key":"space_link","label":"Bucket Space","type":"html"}"#,
        r#"]"#,
    );

    let cluster_prefix = js_str(ctx.cluster_prefix);

    let content = format!(
        r#"<script>window.__CT_TABLE__={{"columns":{columns_json},"rows":{rows_json},"cluster_prefix":"{cluster_prefix}"}};</script>
<div id="ct-root">
<table>
<thead><tr></tr></thead>
<tbody></tbody>
</table>
<div class="ct-footer"></div>
</div>"#,
    );

    components::layout(ctx, &content)
}

pub fn detail_page(ctx: &LayoutContext, info: &RoutingInfo, id: &str) -> String {
    let current_path = format!("{}/ec-mappings/{}", ctx.cluster_prefix, id);
    let mapping_id: u32 = id.parse().unwrap_or(0);

    let mapping = info.cr_ec_mappings.get(id);
    if mapping.is_none() {
        let content = format!(
            r#"<div class="header"><h1>EC Mapping {id}</h1></div>
<div class="error-box">EC Mapping <strong>{id}</strong> not found in routing info.</div>"#,
        );
        let ctx = LayoutContext {
            current_path: &current_path,
            ..ctx.clone()
        };
        return components::layout(&ctx, &content);
    }
    let m = mapping.unwrap();

    let enc_type = components::encoding_type_str(&m.encoding_args.encoding_type);
    let data_k = m.encoding_args.data_fragments;
    let parity_m = m.encoding_args.parity_fragments;
    let word_size = m.encoding_args.word_size;
    let cr_ct = m.cr_chain_table_id;
    let cr_ct_ver = m.cr_chain_table_version;
    let ec_ct = m.ec_chain_table_id;
    let ec_ct_ver = m.ec_chain_table_version;
    let group = m.cr_group_size;
    let cr_ct_link = format!(
        r#"<a href="{}/chains?ct_id={cr_ct}" class="id-link">{cr_ct}</a> (v{cr_ct_ver})"#,
        ctx.cluster_prefix
    );
    let ec_ct_link = format!(
        r#"<a href="{}/chains?ct_id={ec_ct}" class="id-link">{ec_ct}</a> (v{ec_ct_ver})"#,
        ctx.cluster_prefix
    );

    let info_card = format!(
        r#"<div class="detail-card">
  <h3>EC Mapping Info</h3>
  <div class="detail-row"><div class="label">Mapping ID</div><div class="value">{mapping_id}</div></div>
  <div class="detail-row"><div class="label">CR Chain Table</div><div class="value">{cr_ct_link}</div></div>
  <div class="detail-row"><div class="label">EC Chain Table</div><div class="value">{ec_ct_link}</div></div>
  <div class="detail-row"><div class="label">CR Group Size</div><div class="value">{group}</div></div>
</div>"#,
    );

    let encoding_card = format!(
        r#"<div class="detail-card">
  <h3>Encoding Parameters</h3>
  <div class="detail-row"><div class="label">Encoding Type</div><div class="value">{enc_type}</div></div>
  <div class="detail-row"><div class="label">Data Fragments</div><div class="value">{data_k}</div></div>
  <div class="detail-row"><div class="label">Parity Fragments</div><div class="value">{parity_m}</div></div>
  <div class="detail-row"><div class="label">Word Size</div><div class="value">{word_size}</div></div>
</div>"#,
    );

    let back_url = format!("{}/ec-mappings", ctx.cluster_prefix);
    let space_url = format!("{}/ec-mappings/{}/space", ctx.cluster_prefix, mapping_id);
    let content = format!(
        r#"<div class="header">
  <h1>EC Mapping {mapping_id}</h1>
  <div class="meta"><a href="{back_url}" class="id-link">&larr; Back to EC Mappings</a> &middot; <a href="{space_url}" class="id-link">Bucket Space View &rarr;</a></div>
</div>
<div class="detail-grid">
  {info_card}
  {encoding_card}
</div>"#,
    );

    let ctx = LayoutContext {
        current_path: &current_path,
        ..ctx.clone()
    };
    components::layout(&ctx, &content)
}
