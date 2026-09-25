package com.strata.client;

import com.strata.client.Scan.AggPartial;
import com.strata.client.Scan.Aggregate;
import com.strata.client.Scan.ScanRequest;
import com.strata.client.Scan.ScanResult;
import com.strata.client.Types.ColumnarResult;
import com.strata.client.Types.Schema;
import com.strata.client.Types.Value;

import java.util.ArrayList;
import java.util.List;

/**
 * Evaluates a scan locally over a raw extent that was shipped whole.
 *
 * <p>This is the database-tier half of the split. It applies the same predicate
 * and aggregate semantics as a cell, so a query answered in block mode returns
 * exactly what it would have returned offloaded. {@code Main --verify} checks
 * that equivalence on real data rather than assuming it.
 */
public final class BlockMode {

  /** Accumulates one extent's contribution and merges it into {@code acc}. */
  public static void apply(BlockReader reader, ScanRequest req, List<Integer> needed,
                           ScanResult acc) {
    final Schema schema = reader.schema();
    final boolean aggregating = !req.aggregates.isEmpty();

    ScanResult part = new ScanResult();
    if (aggregating) {
      for (Aggregate a : req.aggregates) {
        AggPartial p = new AggPartial();
        p.kind = a.kind;
        part.aggregates.add(p);
      }
    } else {
      Schema out = new Schema();
      for (int c : req.projection) out.add(schema.at(c).name, schema.at(c).type);
      part.rows.schema = out;
    }

    // Column-major accumulators for the projected columns.
    final int np = req.projection.size();
    List<List<Long>> colI = new ArrayList<>();
    List<List<Double>> colD = new ArrayList<>();
    List<List<String>> colS = new ArrayList<>();
    for (int i = 0; i < np; i++) {
      colI.add(new ArrayList<>());
      colD.add(new ArrayList<>());
      colS.add(new ArrayList<>());
    }

    long produced = 0;
    boolean hitLimit = false;

    for (int u = 0; u < reader.unitCount() && !hitLimit; u++) {
      part.stats.unitsTotal++;
      // Block mode ships every byte, but it still does not have to decode every
      // byte: the zone maps travel with the data.
      if (req.filter != null && reader.canSkip(req.filter, reader.directory(u))) {
        part.stats.unitsPruned++;
        continue;
      }

      ColumnarResult block = reader.decodeUnit(u, needed);
      part.stats.rowsScanned += block.rows;

      for (int row = 0; row < block.rows; row++) {
        if (req.filter != null && !req.filter.matches(block, row)) continue;
        part.stats.rowsQualified++;

        if (aggregating) {
          for (int ai = 0; ai < req.aggregates.size(); ai++) {
            Aggregate a = req.aggregates.get(ai);
            AggPartial p = part.aggregates.get(ai);
            if (a.column < 0) { p.count++; continue; }
            p.accumulate(valueAt(block, a.column, row));
          }
          continue;
        }

        for (int pi = 0; pi < np; pi++) {
          int c = req.projection.get(pi);
          switch (schema.at(c).type) {
            case INT64: colI.get(pi).add(block.i64.get(c)[row]); break;
            case DOUBLE: colD.get(pi).add(block.f64.get(c)[row]); break;
            default: colS.get(pi).add(block.str.get(c)[row]); break;
          }
        }
        produced++;
        if (req.limit > 0 && acc.rows.rows + produced >= req.limit) { hitLimit = true; break; }
      }
    }

    if (!aggregating) {
      part.rows.rows = (int) produced;
      for (int pi = 0; pi < np; pi++) {
        int c = req.projection.get(pi);
        switch (schema.at(c).type) {
          case INT64: {
            long[] v = new long[colI.get(pi).size()];
            for (int i = 0; i < v.length; i++) v[i] = colI.get(pi).get(i);
            part.rows.i64.add(v);
            part.rows.f64.add(new double[0]);
            part.rows.str.add(new String[0]);
            break;
          }
          case DOUBLE: {
            double[] v = new double[colD.get(pi).size()];
            for (int i = 0; i < v.length; i++) v[i] = colD.get(pi).get(i);
            part.rows.i64.add(new long[0]);
            part.rows.f64.add(v);
            part.rows.str.add(new String[0]);
            break;
          }
          default: {
            part.rows.i64.add(new long[0]);
            part.rows.f64.add(new double[0]);
            part.rows.str.add(colS.get(pi).toArray(new String[0]));
            break;
          }
        }
      }
    }

    acc.mergeFrom(part);
  }

  private static Value valueAt(ColumnarResult block, int col, int row) {
    switch (block.schema.at(col).type) {
      case INT64: return Value.ofInt(block.i64.get(col)[row]);
      case DOUBLE: return Value.ofDouble(block.f64.get(col)[row]);
      default: return Value.ofString(block.str.get(col)[row]);
    }
  }

  private BlockMode() {}
}
